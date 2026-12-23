#include <gtest/gtest.h>

#include <array>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr auto kTimeout = 10s;
#ifdef _WIN32
constexpr int kSignal = SIGBREAK;
#else
constexpr int kSignal = SIGTERM;
#endif

class ProbeProcess {
public:
    const std::string& start_error() const { return start_error_; }

    ProbeProcess() = default;
    ProbeProcess(const ProbeProcess&) = delete;
    ProbeProcess& operator=(const ProbeProcess&) = delete;

    ~ProbeProcess()
    {
        terminate_and_reap();
#ifdef _WIN32
        if (ready_write_ != nullptr) {
            ::CloseHandle(ready_write_);
        }
        if (ready_read_ != nullptr) {
            ::CloseHandle(ready_read_);
        }
        if (command_write_ != nullptr) {
            ::CloseHandle(command_write_);
        }
        if (command_read_ != nullptr) {
            ::CloseHandle(command_read_);
        }
        if (process_ != nullptr) {
            ::CloseHandle(process_);
        }
        if (job_ != nullptr) {
            // KILL_ON_JOB_CLOSE 是最后兜底：即使测试进程异常退出，probe 也不会孤儿化。
            ::CloseHandle(job_);
        }
#else
        if (ready_pipe_[0] >= 0) {
            ::close(ready_pipe_[0]);
        }
        if (ready_pipe_[1] >= 0) {
            ::close(ready_pipe_[1]);
        }
#endif
    }

    bool start(std::string_view mode)
    {
#ifdef _WIN32
        return start_windows(mode);
#else
        return start_posix(mode);
#endif
    }

    bool wait_until_ready()
    {
#ifdef _WIN32
        const auto deadline = Clock::now() + kTimeout;
        std::array<char, 64> buffer { };
        DWORD available = 0;
        while (Clock::now() < deadline) {
            if (::PeekNamedPipe(ready_read_, nullptr, 0, nullptr, &available, nullptr) && available > 0) {
                DWORD read = 0;
                if (!::ReadFile(ready_read_, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) {
                    return false;
                }
                ready_text_.append(buffer.data(), read);
                return ready_text_.find('\n') != std::string::npos;
            }
            if (::WaitForSingleObject(process_, 0) == WAIT_OBJECT_0) {
                return false;
            }
            std::this_thread::sleep_for(5ms);
        }
        return false;
#else
        const auto deadline = Clock::now() + kTimeout;
        while (Clock::now() < deadline) {
            pollfd fd { ready_pipe_[0], POLLIN, 0 };
            const int remaining = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - Clock::now())
                    .count());
            const int ready = ::poll(&fd, 1, remaining);
            if (ready > 0 && (fd.revents & POLLIN) != 0) {
                std::array<char, 64> buffer { };
                const ssize_t read = ::read(ready_pipe_[0], buffer.data(), buffer.size());
                if (read > 0) {
                    ready_text_.append(buffer.data(), static_cast<std::size_t>(read));
                    if (ready_text_.find('\n') != std::string::npos) {
                        return true;
                    }
                    continue;
                }
                return false;
            }
            if (ready < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        return false;
#endif
    }

    bool wait_for_first_signal()
    {
        constexpr std::string_view token = "signal-guard-first";
        const auto deadline = Clock::now() + kTimeout;
        while (Clock::now() < deadline) {
            if (output_text_.find(token) != std::string::npos) {
                return true;
            }
#ifdef _WIN32
            DWORD available = 0;
            if (::PeekNamedPipe(ready_read_, nullptr, 0, nullptr, &available, nullptr)
                && available > 0) {
                std::array<char, 256> buffer { };
                const DWORD requested = static_cast<DWORD>(
                    std::min<std::size_t>(available, buffer.size()));
                DWORD read = 0;
                if (!::ReadFile(ready_read_, buffer.data(), requested, &read, nullptr)
                    || read == 0) {
                    return false;
                }
                output_text_.append(buffer.data(), read);
                continue;
            }
            if (::WaitForSingleObject(process_, 0) == WAIT_OBJECT_0) {
                drain_output();
                return output_text_.find(token) != std::string::npos;
            }
#else
            pollfd fd { ready_pipe_[0], POLLIN, 0 };
            const int ready = ::poll(&fd, 1, 50);
            if (ready > 0 && (fd.revents & POLLIN) != 0) {
                std::array<char, 256> buffer { };
                const ssize_t read = ::read(ready_pipe_[0], buffer.data(), buffer.size());
                if (read > 0) {
                    output_text_.append(buffer.data(), static_cast<std::size_t>(read));
                    continue;
                }
                return false;
            }
            if (ready < 0 && errno == EINTR) {
                continue;
            }
            if (ready > 0 && (fd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
                drain_output();
                return output_text_.find(token) != std::string::npos;
            }
#endif
            std::this_thread::sleep_for(5ms);
        }
        drain_output();
        return output_text_.find(token) != std::string::npos;
    }

    bool send_signal([[maybe_unused]] bool second = false)
    {
#ifdef _WIN32
        const char command = second ? '2' : '1';
        DWORD written = 0;
        return ::WriteFile(command_write_, &command, 1, &written, nullptr) != 0
            && written == 1;
#else
        return ::kill(pid_, kSignal) == 0;
#endif
    }

    std::optional<int> wait_for_exit()
    {
        const auto deadline = Clock::now() + kTimeout;
#ifdef _WIN32
        for (;;) {
            const auto remaining_count = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - Clock::now())
                                             .count();
            const DWORD remaining = remaining_count > 0 ? static_cast<DWORD>(remaining_count) : 0;
            const DWORD waited = ::WaitForSingleObject(process_, remaining);
            if (waited == WAIT_OBJECT_0) {
                DWORD code = 1;
                if (!::GetExitCodeProcess(process_, &code)) {
                    terminate_and_reap();
                    return std::nullopt;
                }
                reaped_ = true;
                return static_cast<int>(code);
            }
            terminate_and_reap();
            return std::nullopt;
        }
#else
        for (;;) {
            int status = 0;
            const pid_t waited = ::waitpid(pid_, &status, WNOHANG);
            if (waited == pid_) {
                reaped_ = true;
                if (WIFEXITED(status)) {
                    return WEXITSTATUS(status);
                }
                if (WIFSIGNALED(status)) {
                    return 128 + WTERMSIG(status);
                }
                return std::nullopt;
            }
            if (waited < 0 && errno == EINTR) {
                continue;
            }
            if (waited < 0 || Clock::now() >= deadline) {
                terminate_and_reap();
                return std::nullopt;
            }
            std::this_thread::sleep_for(5ms);
        }
#endif
    }

    std::string drain_output()
    {
#ifdef _WIN32
        std::array<char, 4096> buffer { };
        for (;;) {
            DWORD available = 0;
            if (!::PeekNamedPipe(ready_read_, nullptr, 0, nullptr, &available, nullptr)
                || available == 0) {
                break;
            }
            DWORD read = 0;
            const DWORD requested = static_cast<DWORD>(std::min<std::size_t>(available, buffer.size()));
            if (!::ReadFile(ready_read_, buffer.data(), requested, &read, nullptr) || read == 0) {
                break;
            }
            output_text_.append(buffer.data(), read);
        }
#else
        for (;;) {
            pollfd fd { ready_pipe_[0], POLLIN, 0 };
            const int ready = ::poll(&fd, 1, 0);
            if (ready <= 0 || (fd.revents & POLLIN) == 0) {
                break;
            }
            std::array<char, 256> buffer { };
            const ssize_t read = ::read(ready_pipe_[0], buffer.data(), buffer.size());
            if (read <= 0) {
                break;
            }
            output_text_.append(buffer.data(), static_cast<std::size_t>(read));
        }
#endif
        return output_text_;
    }

    void terminate_and_reap()
    {
        if (reaped_) {
            return;
        }
#ifdef _WIN32
        if (process_ != nullptr) {
            ::TerminateProcess(process_, 1);
            ::WaitForSingleObject(process_, static_cast<DWORD>(kTimeout.count() * 1000));
            reaped_ = true;
        }
#else
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            int status = 0;
            while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
            }
            reaped_ = true;
        }
#endif
    }

private:
#ifdef _WIN32
    std::wstring wide(std::string_view value) const
    {
        if (value.empty()) {
            return { };
        }
        const int size = ::MultiByteToWideChar(CP_UTF8, 0, value.data(),
            static_cast<int>(value.size()), nullptr, 0);
        if (size <= 0) {
            return { };
        }
        std::wstring result(static_cast<std::size_t>(size), L'\0');
        ::MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
            result.data(), size);
        return result;
    }

    bool start_windows(std::string_view mode)
    {
        SECURITY_ATTRIBUTES inheritable { sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
        if (!::CreatePipe(&ready_read_, &ready_write_, &inheritable, 0)) {
            ready_read_ = ready_write_ = nullptr;
            return false;
        }
        ::SetHandleInformation(ready_read_, HANDLE_FLAG_INHERIT, 0);
        if (!::CreatePipe(&command_read_, &command_write_, &inheritable, 0)) {
            command_read_ = command_write_ = nullptr;
            start_error_ = "CreatePipe(command) error " + std::to_string(::GetLastError());
            return false;
        }
        ::SetHandleInformation(command_write_, HANDLE_FLAG_INHERIT, 0);

        const std::wstring executable = wide(AQUA_SIGNAL_GUARD_PROBE);
        if (executable.empty()) {
            start_error_ = "empty executable path";
            return false;
        }
        std::wstring command = mode == "forced"
            ? L"aqua_signal_guard_probe forced"
            : L"aqua_signal_guard_probe graceful";
        STARTUPINFOW startup { };
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        startup.wShowWindow = SW_HIDE;
        startup.hStdInput = command_read_;
        startup.hStdOutput = ready_write_;
        startup.hStdError = ready_write_;
        PROCESS_INFORMATION info { };
        const BOOL started = ::CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr,
            TRUE, CREATE_NEW_PROCESS_GROUP | CREATE_NEW_CONSOLE, nullptr,
            nullptr, &startup, &info);
        ::CloseHandle(command_read_);
        command_read_ = nullptr;
        if (!started) {
            start_error_ = "CreateProcessW error " + std::to_string(::GetLastError());
            return false;
        }
        ::CloseHandle(info.hThread);
        job_ = ::CreateJobObjectW(nullptr, nullptr);
        if (job_ != nullptr) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits { };
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (!::SetInformationJobObject(job_, JobObjectExtendedLimitInformation,
                    &limits, sizeof(limits))
                || !::AssignProcessToJobObject(job_, info.hProcess)) {
                ::CloseHandle(job_);
                job_ = nullptr;
            }
        }
        ::CloseHandle(ready_write_);
        ready_write_ = nullptr;
        process_ = info.hProcess;
        return true;
    }
#else
    bool start_posix(std::string_view mode)
    {
        if (::pipe(ready_pipe_) != 0) {
            return false;
        }
        const int flags = ::fcntl(ready_pipe_[1], F_GETFD);
        if (flags < 0 || ::fcntl(ready_pipe_[1], F_SETFD, flags & ~FD_CLOEXEC) != 0) {
            return false;
        }
        const std::string executable(AQUA_SIGNAL_GUARD_PROBE);
        const std::string mode_string(mode);
        pid_ = ::fork();
        if (pid_ < 0) {
            return false;
        }
        if (pid_ == 0) {
            ::close(ready_pipe_[0]);
            const int nul = ::open("/dev/null", O_RDWR);
            if (nul >= 0) {
                ::dup2(nul, STDIN_FILENO);
                ::dup2(ready_pipe_[1], STDOUT_FILENO);
                ::dup2(nul, STDERR_FILENO);
                if (ready_pipe_[1] > STDERR_FILENO) {
                    ::close(ready_pipe_[1]);
                }
                if (nul > STDERR_FILENO) {
                    ::close(nul);
                }
            }
            ::execl(executable.c_str(), executable.c_str(), mode_string.c_str(),
                static_cast<char*>(nullptr));
            ::_exit(127);
        }
        ::close(ready_pipe_[1]);
        ready_pipe_[1] = -1;
        return true;
    }
#endif

#ifdef _WIN32
    HANDLE process_ = nullptr;
    HANDLE job_ = nullptr;
    HANDLE ready_read_ = nullptr;
    HANDLE ready_write_ = nullptr;
    HANDLE command_read_ = nullptr;
    HANDLE command_write_ = nullptr;
#else
    pid_t pid_ = -1;
    int ready_pipe_[2] { -1, -1 };
#endif
    bool reaped_ = false;
    std::string start_error_;
    std::string ready_text_;
    std::string output_text_;
};

TEST(CliSignalGuardTest, FirstSignalExitsGracefully)
{
    ProbeProcess probe;
    ASSERT_TRUE(probe.start("graceful")) << probe.start_error();
    ASSERT_TRUE(probe.wait_until_ready());
#ifdef _WIN32
    const bool sent = probe.send_signal();
    ASSERT_TRUE(sent) << "signal command write failed, Win32 error " << ::GetLastError();
#else
    ASSERT_TRUE(probe.send_signal());
#endif
    ASSERT_TRUE(probe.wait_for_first_signal()) << probe.drain_output();
    const auto exit_code = probe.wait_for_exit();
    ASSERT_TRUE(exit_code.has_value()) << "probe did not exit within 10 seconds";
    EXPECT_EQ(*exit_code, 0) << probe.drain_output();
}

TEST(CliSignalGuardTest, SecondSignalExitsWithSignalNumber)
{
    ProbeProcess probe;
    ASSERT_TRUE(probe.start("forced")) << probe.start_error();
    ASSERT_TRUE(probe.wait_until_ready());
#ifdef _WIN32
    const bool sent = probe.send_signal();
    ASSERT_TRUE(sent) << "signal command write failed, Win32 error " << ::GetLastError();
#else
    ASSERT_TRUE(probe.send_signal());
#endif
    ASSERT_TRUE(probe.wait_for_first_signal()) << probe.drain_output();
#ifdef _WIN32
    const bool sent_second = probe.send_signal(true);
    ASSERT_TRUE(sent_second) << "second signal command write failed, Win32 error "
                             << ::GetLastError();
#else
    ASSERT_TRUE(probe.send_signal());
#endif
    const auto exit_code = probe.wait_for_exit();
    ASSERT_TRUE(exit_code.has_value()) << "probe did not force-exit within 10 seconds";
    EXPECT_EQ(*exit_code, 128 + kSignal) << probe.drain_output();
}

} // namespace
