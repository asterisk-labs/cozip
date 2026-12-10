#include "process.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
#endif

namespace karu::os {
namespace {

constexpr std::size_t ERROR_OUTPUT_LIMIT = 1024;

enum class PipeState { Open, Closed, Full };

// Returns false when the text would grow past limit; the excess is dropped.
bool append_bounded(std::string& text, const char* data, std::size_t size, std::size_t limit) {
    const std::size_t room = limit - std::min(limit, text.size());
    text.append(data, std::min(size, room));
    return size <= room;
}

#ifdef _WIN32

class Handle {
  public:
    Handle() = default;
    explicit Handle(HANDLE value) : value_(value) {}
    ~Handle() {
        if (value_ != nullptr && value_ != INVALID_HANDLE_VALUE)
            CloseHandle(value_);
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value_(other.release()) {}
    Handle& operator=(Handle&& other) noexcept {
        if (this != &other) {
            Handle replacement(other.release());
            std::swap(value_, replacement.value_);
        }
        return *this;
    }

    [[nodiscard]] HANDLE get() const noexcept { return value_; }
    [[nodiscard]] HANDLE release() noexcept { return std::exchange(value_, INVALID_HANDLE_VALUE); }
    void reset(HANDLE value = INVALID_HANDLE_VALUE) noexcept {
        Handle replacement(value);
        std::swap(value_, replacement.value_);
    }

  private:
    HANDLE value_ = INVALID_HANDLE_VALUE;
};

std::error_code windows_error(DWORD value = GetLastError()) {
    return {static_cast<int>(value), std::system_category()};
}

std::expected<std::wstring, std::error_code> wide(std::string_view text) {
    if (text.empty())
        return std::wstring{};
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return std::unexpected(std::make_error_code(std::errc::value_too_large));
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                         static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0)
        return std::unexpected(windows_error());
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                            static_cast<int>(text.size()), result.data(), size) != size) {
        return std::unexpected(windows_error());
    }
    return result;
}

void terminate_process(HANDLE process, HANDLE job) noexcept {
    if (job == nullptr || !TerminateJobObject(job, 1))
        TerminateProcess(process, 1);
    WaitForSingleObject(process, 5'000);
}

// A pipe whose write end the child can inherit.
std::error_code create_pipe(Handle& read_end, Handle& write_end) {
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE raw_read = INVALID_HANDLE_VALUE;
    HANDLE raw_write = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&raw_read, &raw_write, &security, 0))
        return windows_error();
    read_end.reset(raw_read);
    write_end.reset(raw_write);
    if (!SetHandleInformation(read_end.get(), HANDLE_FLAG_INHERIT, 0))
        return windows_error();
    return {};
}

// With bInheritHandles, CreateProcessW hands the child every inheritable
// handle in the process, other helpers' pipes included, unless an attribute
// list names the ones it may have.
class HandleList {
  public:
    HandleList() = default;
    ~HandleList() {
        if (initialized_)
            DeleteProcThreadAttributeList(get());
    }
    HandleList(const HandleList&) = delete;
    HandleList& operator=(const HandleList&) = delete;

    // The list points into handles, which must outlive CreateProcessW.
    std::error_code assign(std::span<HANDLE> handles) {
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        if (size == 0)
            return windows_error();
        storage_ = std::make_unique<std::byte[]>(size);
        if (!InitializeProcThreadAttributeList(get(), 1, 0, &size))
            return windows_error();
        initialized_ = true;
        if (!UpdateProcThreadAttribute(get(), 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(),
                                       handles.size_bytes(), nullptr, nullptr)) {
            return windows_error();
        }
        return {};
    }

    [[nodiscard]] LPPROC_THREAD_ATTRIBUTE_LIST get() const noexcept {
        return reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.get());
    }

  private:
    std::unique_ptr<std::byte[]> storage_;
    bool initialized_ = false;
};

// Reads what the pipe holds without blocking, and closes it at end of file.
std::expected<PipeState, std::error_code> read_available(Handle& pipe, std::string& text,
                                                         std::size_t limit) {
    if (pipe.get() == INVALID_HANDLE_VALUE)
        return PipeState::Closed;
    DWORD available = 0;
    if (!PeekNamedPipe(pipe.get(), nullptr, 0, nullptr, &available, nullptr)) {
        const DWORD error = GetLastError();
        if (error != ERROR_BROKEN_PIPE)
            return std::unexpected(windows_error(error));
        pipe.reset();
        return PipeState::Closed;
    }
    while (available > 0) {
        std::array<char, 4096> buffer{};
        DWORD read = 0;
        const DWORD wanted = std::min<DWORD>(available, static_cast<DWORD>(buffer.size()));
        if (!ReadFile(pipe.get(), buffer.data(), wanted, &read, nullptr)) {
            const DWORD error = GetLastError();
            if (error != ERROR_BROKEN_PIPE)
                return std::unexpected(windows_error(error));
            pipe.reset();
            return PipeState::Closed;
        }
        if (!append_bounded(text, buffer.data(), read, limit))
            return PipeState::Full;
        available -= std::min(available, read);
    }
    return PipeState::Open;
}

#else

class Descriptor {
  public:
    explicit Descriptor(int value) noexcept : value_(value) {}
    ~Descriptor() { reset(); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;

    [[nodiscard]] int get() const noexcept { return value_; }
    void reset() noexcept {
        if (value_ >= 0)
            ::close(value_);
        value_ = -1;
    }

  private:
    int value_;
};

void wait_for_child(pid_t child, int& status) noexcept {
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
}

void terminate_process(pid_t child, int& status) noexcept {
    // The child creates its own process group before invoking the shell. Kill
    // the group so a credential helper cannot leave descendants behind.
    ::kill(-child, SIGKILL);
    ::kill(child, SIGKILL);
    wait_for_child(child, status);
}

// Open a pipe above stderr with both ends close-on-exec.
int open_pipe(int descriptors[2]) noexcept {
#ifdef __APPLE__
    if (::pipe(descriptors) != 0)
        return -1;
#else
    if (::pipe2(descriptors, O_CLOEXEC) != 0)
        return -1;
#endif
    for (int index = 0; index < 2; ++index) {
        // An end on a standard descriptor would collide with the child's stdout.
        const int moved = ::fcntl(descriptors[index], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        const int error = errno;
        ::close(descriptors[index]);
        descriptors[index] = moved;
        if (moved < 0) {
            ::close(descriptors[1 - index]);
            errno = error;
            return -1;
        }
    }
    return 0;
}

std::error_code setup_spawn(posix_spawn_file_actions_t& actions, posix_spawnattr_t& attributes,
                            const int output[2], const int errors[2]) {
    int status = posix_spawn_file_actions_init(&actions);
    if (status != 0)
        return {status, std::generic_category()};

    status = posix_spawnattr_init(&attributes);
    if (status != 0) {
        posix_spawn_file_actions_destroy(&actions);
        return {status, std::generic_category()};
    }

    const auto add_action = [&](int result) {
        if (status == 0 && result != 0)
            status = result;
    };
    add_action(posix_spawn_file_actions_adddup2(&actions, output[1], STDOUT_FILENO));
    add_action(posix_spawn_file_actions_adddup2(&actions, errors[1], STDERR_FILENO));
    for (const int descriptor : {output[0], output[1], errors[0], errors[1]})
        add_action(posix_spawn_file_actions_addclose(&actions, descriptor));
    short flags = POSIX_SPAWN_SETPGROUP;
#ifdef __APPLE__
    // Without pipe2 another thread's pipe can be inheritable for a moment, so
    // the child takes only the standard descriptors.
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
    if (::fcntl(STDIN_FILENO, F_GETFD, 0) >= 0)
        add_action(posix_spawn_file_actions_addinherit_np(&actions, STDIN_FILENO));
#endif
    add_action(posix_spawnattr_setflags(&attributes, flags));
    add_action(posix_spawnattr_setpgroup(&attributes, 0));

    if (status != 0) {
        posix_spawnattr_destroy(&attributes);
        posix_spawn_file_actions_destroy(&actions);
        return {status, std::generic_category()};
    }
    return {};
}

// Reads what the pipe holds without blocking, and closes it at end of file.
std::expected<PipeState, std::error_code> read_available(Descriptor& pipe, std::string& text,
                                                         std::size_t limit) {
    while (pipe.get() >= 0) {
        std::array<char, 4096> buffer{};
        const ssize_t read = ::read(pipe.get(), buffer.data(), buffer.size());
        if (read > 0) {
            if (!append_bounded(text, buffer.data(), static_cast<std::size_t>(read), limit))
                return PipeState::Full;
        } else if (read == 0) {
            pipe.reset();
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return PipeState::Open;
        } else if (errno != EINTR) {
            return std::unexpected(std::error_code(errno, std::generic_category()));
        }
    }
    return PipeState::Closed;
}

#endif

} // namespace

std::expected<CommandResult, std::error_code>
run_command(std::string_view command, std::size_t output_limit, std::chrono::milliseconds timeout) {
    if (command.empty() || command.find('\0') != std::string_view::npos)
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));

    const bool have_timeout = timeout > std::chrono::milliseconds::zero();
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    CommandResult result;

#ifdef _WIN32
    auto command_wide = wide(command);
    if (!command_wide)
        return std::unexpected(command_wide.error());

    std::array<wchar_t, MAX_PATH> shell_buffer{};
    const DWORD shell_size = GetEnvironmentVariableW(L"COMSPEC", shell_buffer.data(),
                                                     static_cast<DWORD>(shell_buffer.size()));
    const std::wstring shell = shell_size > 0 && shell_size < shell_buffer.size()
                                   ? std::wstring(shell_buffer.data(), shell_size)
                                   : L"C:\\Windows\\System32\\cmd.exe";
    std::wstring command_line = L"\"" + shell + L"\" /D /S /C \"" + *command_wide + L"\"";

    Handle output;
    Handle output_write;
    Handle errors;
    Handle errors_write;
    if (const std::error_code error = create_pipe(output, output_write))
        return std::unexpected(error);
    if (const std::error_code error = create_pipe(errors, errors_write))
        return std::unexpected(error);

    // The handle list accepts only inheritable handles, and the host's stdin
    // need not be one.
    Handle input;
    const HANDLE host_input = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE input_copy = nullptr;
    if (host_input != nullptr && host_input != INVALID_HANDLE_VALUE &&
        DuplicateHandle(GetCurrentProcess(), host_input, GetCurrentProcess(), &input_copy, 0, TRUE,
                        DUPLICATE_SAME_ACCESS)) {
        input.reset(input_copy);
    }
    std::array<HANDLE, 3> inherited{output_write.get(), errors_write.get(), input.get()};
    const std::size_t inherited_count = input.get() == INVALID_HANDLE_VALUE ? 2 : 3;
    HandleList handle_list;
    if (const std::error_code error =
            handle_list.assign(std::span(inherited.data(), inherited_count))) {
        return std::unexpected(error);
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = static_cast<DWORD>(sizeof(startup));
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = input.get();
    startup.StartupInfo.hStdOutput = output_write.get();
    startup.StartupInfo.hStdError = errors_write.get();
    startup.lpAttributeList = handle_list.get();
    PROCESS_INFORMATION process_info{};
    const DWORD flags = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED |
                        EXTENDED_STARTUPINFO_PRESENT;
    if (!CreateProcessW(shell.c_str(), command_line.data(), nullptr, nullptr, TRUE, flags, nullptr,
                        nullptr, &startup.StartupInfo, &process_info)) {
        return std::unexpected(windows_error());
    }
    Handle process(process_info.hProcess);
    Handle thread(process_info.hThread);

    // Best effort: a job lets timeout cleanup include helpers spawned by the
    // command. The fallback still terminates the direct child.
    Handle job(CreateJobObjectW(nullptr, nullptr));
    bool assigned_to_job = false;
    if (job.get() != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits,
                                    static_cast<DWORD>(sizeof(limits))) &&
            AssignProcessToJobObject(job.get(), process.get())) {
            assigned_to_job = true;
        }
    }
    if (ResumeThread(thread.get()) == static_cast<DWORD>(-1)) {
        const std::error_code error = windows_error();
        terminate_process(process.get(), assigned_to_job ? job.get() : nullptr);
        return std::unexpected(error);
    }
    thread.reset();
    output_write.reset();
    errors_write.reset();
    input.reset();

    bool process_finished = false;
    // stderr is drained but not waited for: a background process the helper
    // started may hold it open after the helper itself has exited.
    while (output.get() != INVALID_HANDLE_VALUE || !process_finished) {
        const auto output_state = read_available(output, result.output, output_limit);
        const auto error_state = read_available(errors, result.error_output, ERROR_OUTPUT_LIMIT);
        if (!output_state || !error_state) {
            terminate_process(process.get(), assigned_to_job ? job.get() : nullptr);
            return std::unexpected(output_state ? error_state.error() : output_state.error());
        }
        if (*output_state == PipeState::Full) {
            result.output_limit_exceeded = true;
            terminate_process(process.get(), assigned_to_job ? job.get() : nullptr);
            return result;
        }

        process_finished = WaitForSingleObject(process.get(), 0) == WAIT_OBJECT_0;
        if (have_timeout && std::chrono::steady_clock::now() >= deadline) {
            result.timed_out = true;
            terminate_process(process.get(), assigned_to_job ? job.get() : nullptr);
            return result;
        }
        if (output.get() != INVALID_HANDLE_VALUE || !process_finished)
            Sleep(10);
    }
    static_cast<void>(read_available(errors, result.error_output, ERROR_OUTPUT_LIMIT));

    DWORD exit_code = 0;
    if (!GetExitCodeProcess(process.get(), &exit_code))
        return std::unexpected(windows_error());
    result.exit_code = static_cast<int>(exit_code);
#else
    std::string command_copy(command);
    int output_pipe[2]{};
    if (open_pipe(output_pipe) != 0)
        return std::unexpected(std::error_code(errno, std::generic_category()));
    Descriptor output(output_pipe[0]);
    Descriptor output_write(output_pipe[1]);
    int error_pipe[2]{};
    if (open_pipe(error_pipe) != 0)
        return std::unexpected(std::error_code(errno, std::generic_category()));
    Descriptor errors(error_pipe[0]);
    Descriptor errors_write(error_pipe[1]);

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    if (const std::error_code error = setup_spawn(actions, attributes, output_pipe, error_pipe))
        return std::unexpected(error);

    std::array<char, 3> shell_name{'s', 'h', '\0'};
    std::array<char, 3> option{'-', 'c', '\0'};
    char* arguments[]{shell_name.data(), option.data(), command_copy.data(), nullptr};
    pid_t child = -1;
    const int spawn_status =
        posix_spawn(&child, "/bin/sh", &actions, &attributes, arguments, environ);
    posix_spawnattr_destroy(&attributes);
    posix_spawn_file_actions_destroy(&actions);
    output_write.reset();
    errors_write.reset();
    if (spawn_status != 0)
        return std::unexpected(std::error_code(spawn_status, std::generic_category()));

    int status = 0;
    for (const int descriptor : {output.get(), errors.get()}) {
        const int flags = ::fcntl(descriptor, F_GETFL, 0);
        if (flags < 0 || ::fcntl(descriptor, F_SETFL, flags | O_NONBLOCK) < 0) {
            const std::error_code error(errno, std::generic_category());
            terminate_process(child, status);
            return std::unexpected(error);
        }
    }

    bool child_finished = false;
    // A reaped child's pid may be reused; only its process group is left to kill.
    const auto stop = [&] {
        if (child_finished)
            ::kill(-child, SIGKILL);
        else
            terminate_process(child, status);
    };
    // stderr is drained but not waited for: a background process the helper
    // started may hold it open after the helper itself has exited.
    while (output.get() >= 0 || !child_finished) {
        const auto output_state = read_available(output, result.output, output_limit);
        const auto error_state = read_available(errors, result.error_output, ERROR_OUTPUT_LIMIT);
        if (!output_state || !error_state) {
            stop();
            return std::unexpected(output_state ? error_state.error() : output_state.error());
        }
        if (*output_state == PipeState::Full) {
            result.output_limit_exceeded = true;
            stop();
            return result;
        }

        if (!child_finished) {
            const pid_t waited = ::waitpid(child, &status, WNOHANG);
            if (waited == child) {
                child_finished = true;
            } else if (waited < 0 && errno != EINTR) {
                const std::error_code error(errno, std::generic_category());
                ::kill(-child, SIGKILL);
                ::kill(child, SIGKILL);
                return std::unexpected(error);
            }
        }
        if (have_timeout && std::chrono::steady_clock::now() >= deadline) {
            result.timed_out = true;
            stop();
            return result;
        }
        if (output.get() >= 0 || !child_finished) {
            const auto remaining = have_timeout
                                       ? std::chrono::duration_cast<std::chrono::milliseconds>(
                                             deadline - std::chrono::steady_clock::now())
                                       : std::chrono::milliseconds(50);
            const int wait_ms =
                static_cast<int>(std::clamp<std::int64_t>(remaining.count(), 1, 50));
            // poll skips the negative descriptor of a closed pipe, so once both
            // are closed this waits for the child instead of returning at once.
            std::array<pollfd, 2> pipes{{{output.get(), POLLIN, 0}, {errors.get(), POLLIN, 0}}};
            ::poll(pipes.data(), pipes.size(), wait_ms);
        }
    }
    static_cast<void>(read_available(errors, result.error_output, ERROR_OUTPUT_LIMIT));
    if (WIFEXITED(status))
        result.exit_code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status))
        result.exit_code = 128 + WTERMSIG(status);
#endif

    return result;
}

} // namespace karu::os
