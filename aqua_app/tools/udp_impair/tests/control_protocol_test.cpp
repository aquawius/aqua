#include "control.h"
#include "impair_engine.h"

#include <gtest/gtest.h>

#include <asio.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <csignal>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifndef _WIN32
extern char** environ;
#endif

namespace {

using namespace aqua::impair;
using asio::ip::tcp;
using namespace std::chrono_literals;

struct IoThread {
    explicit IoThread(asio::io_context& io)
        : thread([&io](std::stop_token st) {
            std::stop_callback cb(st, [&io] { io.stop(); });
            const auto guard = asio::make_work_guard(io);
            io.run();
        })
    {
    }

    std::jthread thread;
};

void set_recv_timeout(tcp::socket& socket, unsigned ms)
{
#ifdef _WIN32
    const DWORD tv = ms;
    ::setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    const timeval tv { static_cast<long>(ms / 1000), static_cast<long>((ms % 1000) * 1000) };
    ::setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
}

void set_send_timeout(tcp::socket& socket, unsigned ms)
{
#ifdef _WIN32
    const DWORD tv = ms;
    ::setsockopt(socket.native_handle(), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    const timeval tv { static_cast<long>(ms / 1000), static_cast<long>((ms % 1000) * 1000) };
    ::setsockopt(socket.native_handle(), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

bool send_all_native(tcp::socket::native_handle_type socket, const char* data, std::size_t size)
{
    while (size != 0) {
#ifdef _WIN32
        const int count = ::send(socket, data, static_cast<int>(std::min<std::size_t>(size, std::numeric_limits<int>::max())), 0);
        if (count > 0) {
            data += count;
            size -= static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && ::WSAGetLastError() == WSAEINTR) {
            continue;
        }
#else
        const auto count = ::write(socket, data, size);
        if (count > 0) {
            data += count;
            size -= static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
#endif
        return false;
    }
    return true;
}

bool is_peer_close(const asio::error_code& ec)
{
    return ec == asio::error::eof || ec == asio::error::connection_reset
        || ec == asio::error::connection_aborted || ec == asio::error::broken_pipe;
}

#ifdef _WIN32
std::wstring wide_arg(std::string_view value)
{
    if (value.empty()) {
        return { };
    }
    const int size = ::MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (size <= 0) {
        return { };
    }
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), size);
    return result;
}

// CreateProcess 的 lpCommandLine 使用 CRT 规则：引号内反斜杠需在引号前成对转义。
std::wstring quote_windows_arg(std::wstring_view value)
{
    std::wstring result = L"\"";
    std::size_t slashes = 0;
    for (const wchar_t c : value) {
        if (c == L'\\') {
            ++slashes;
        } else if (c == L'"') {
            result.append(slashes * 2 + 1, L'\\');
            result.push_back(L'"');
            slashes = 0;
        } else {
            result.append(slashes, L'\\');
            result.push_back(c);
            slashes = 0;
        }
    }
    result.append(slashes * 2, L'\\');
    result.push_back(L'"');
    return result;
}
#endif

// TEST-only 直接进程启动：绝不经过 cmd.exe/sh。Windows 显式引用可执行路径并重定向到 NUL；
// POSIX 用 posix_spawnp 的 argv 与 /dev/null file actions，路径和参数均保持字面量。
std::optional<int> run_process(const std::string& executable, const std::vector<std::string>& args)
{
#ifdef _WIN32
    const std::wstring exe = wide_arg(executable);
    if (exe.empty()) {
        return std::nullopt;
    }
    std::wstring command = quote_windows_arg(exe);
    for (const auto& arg : args) {
        command.push_back(L' ');
        command += quote_windows_arg(wide_arg(arg));
    }
    struct Handles {
        HANDLE process = nullptr;
        HANDLE thread = nullptr;
        HANDLE nul = nullptr;
        ~Handles()
        {
            if (process != nullptr) {
                ::CloseHandle(process);
            }
            if (thread != nullptr) {
                ::CloseHandle(thread);
            }
            if (nul != nullptr) {
                ::CloseHandle(nul);
            }
        }
    } handles;
    handles.nul = ::CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handles.nul == INVALID_HANDLE_VALUE) {
        handles.nul = nullptr;
        return std::nullopt;
    }
    ::SetHandleInformation(handles.nul, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    STARTUPINFOW si { };
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = handles.nul;
    si.hStdOutput = handles.nul;
    si.hStdError = handles.nul;
    PROCESS_INFORMATION pi { };
    if (!::CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
            nullptr, nullptr, &si, &pi)) {
        return std::nullopt;
    }
    handles.process = pi.hProcess;
    handles.thread = pi.hThread;
    if (::WaitForSingleObject(handles.process, 5000) != WAIT_OBJECT_0) {
        ::TerminateProcess(handles.process, 1);
        ::WaitForSingleObject(handles.process, 5000);
        return std::nullopt;
    }
    DWORD code = 1;
    if (!::GetExitCodeProcess(handles.process, &code)) {
        return std::nullopt;
    }
    return static_cast<int>(code);
#else
    std::vector<std::string> owned { executable };
    owned.insert(owned.end(), args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(owned.size() + 1);
    for (auto& arg : owned) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    if (::posix_spawn_file_actions_init(&actions) != 0) {
        return std::nullopt;
    }
    if (::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0) != 0
        || ::posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) != 0) {
        ::posix_spawn_file_actions_destroy(&actions);
        return std::nullopt;
    }
    pid_t pid = -1;
    const int spawned = ::posix_spawnp(&pid, executable.c_str(), &actions, nullptr, argv.data(), environ);
    ::posix_spawn_file_actions_destroy(&actions);
    if (spawned != 0) {
        return std::nullopt;
    }
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    for (;;) {
        int status = 0;
        const pid_t waited = ::waitpid(pid, &status, WNOHANG);
        if (waited == pid) {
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
        if (waited < 0 || std::chrono::steady_clock::now() >= deadline) {
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            return std::nullopt;
        }
        std::this_thread::sleep_for(5ms);
    }
#endif
}

struct ControlFixture : ::testing::Test {
    asio::io_context io;
    Clock clock;
    ImpairEngine engine { 42 };
    std::mutex reset_mutex;
    std::condition_variable reset_cv;
    std::atomic<std::size_t> resets { 0 };
    CommandHandler handler { engine, { },
        [this] {
            ++resets;
            std::lock_guard lock(reset_mutex);
            reset_cv.notify_all();
        },
        { } };
    ControlServer ctl { io, handler, clock, 0 };
    IoThread thread { io };

    tcp::endpoint endpoint() const
    {
        return tcp::endpoint(asio::ip::make_address("127.0.0.1"), ctl.port());
    }

    tcp::socket connect()
    {
        tcp::socket socket(io);
        socket.connect(endpoint());
        return socket;
    }

    bool read_lines(tcp::socket& socket, std::size_t expected, std::string& acc)
    {
        set_recv_timeout(socket, 3000);
        std::array<char, 4096> buf { };
        while (std::count(acc.begin(), acc.end(), '\n') < static_cast<std::ptrdiff_t>(expected)) {
            asio::error_code ec;
            const std::size_t n = socket.read_some(asio::buffer(buf), ec);
            if (ec) {
                return false;
            }
            acc.append(buf.data(), n);
        }
        return true;
    }

    bool read_until_peer_close(tcp::socket& socket, std::string& acc)
    {
        set_recv_timeout(socket, 3000);
        std::array<char, 4096> buf { };
        for (;;) {
            asio::error_code ec;
            const std::size_t n = socket.read_some(asio::buffer(buf), ec);
            if (is_peer_close(ec)) {
                return true;
            }
            if (ec) {
                return false;
            }
            acc.append(buf.data(), n);
        }
    }

    std::vector<std::string> ctl_cmd(const std::string& line, std::size_t expected_lines)
    {
        auto socket = connect();
        asio::error_code ec;
        asio::write(socket, asio::buffer(line + "\n"), ec);
        if (ec) {
            return { };
        }
        std::string acc;
        if (!read_lines(socket, expected_lines, acc)) {
            return { };
        }
        std::vector<std::string> lines;
        std::size_t start = 0;
        while (start < acc.size()) {
            const auto nl = acc.find('\n', start);
            if (nl == std::string::npos) {
                break;
            }
            lines.push_back(acc.substr(start, nl - start));
            start = nl + 1;
        }
        return lines;
    }
};

struct HandlerFixture : ::testing::Test {
    ImpairEngine engine { 42 };
    std::vector<std::uint64_t> discarded;
    int reset_calls = 0;
    std::vector<Direction> cleared;
    CommandHandler handler { engine,
        [this](const std::vector<std::uint64_t>& ids) { discarded.insert(discarded.end(), ids.begin(), ids.end()); },
        [this] { ++reset_calls; },
        [this](Direction dir) { cleared.push_back(dir); } };

    std::vector<std::string> cmd(const std::string& line, double now = 0.0)
    {
        return handler.handle(line, now);
    }
};

TEST_F(HandlerFixture, SetLossRoundTrip)
{
    EXPECT_EQ(cmd("set down loss 0.01"), std::vector<std::string> { "OK" });
    EXPECT_DOUBLE_EQ(engine.config(Direction::Down).loss_p, 0.01);
    EXPECT_DOUBLE_EQ(engine.config(Direction::Up).loss_p, 0.0);
    EXPECT_EQ(cmd("set up loss 0.5"), std::vector<std::string> { "OK" });
    EXPECT_DOUBLE_EQ(engine.config(Direction::Up).loss_p, 0.5);
}

TEST_F(HandlerFixture, AllModelsAccepted)
{
    EXPECT_EQ(cmd("set down delay 20 5"), std::vector<std::string> { "OK" });
    EXPECT_EQ(cmd("set down delay 20"), std::vector<std::string> { "OK" });
    EXPECT_EQ(cmd("ramp down delay 0 50 10"), std::vector<std::string> { "OK" });
    EXPECT_EQ(cmd("set down burst 0.3 200"), std::vector<std::string> { "OK" });
    EXPECT_EQ(cmd("set down reorder 10 15"), std::vector<std::string> { "OK" });
    EXPECT_EQ(cmd("set down rate 400000"), std::vector<std::string> { "OK" });
    EXPECT_EQ(cmd("set down dup 0.1"), std::vector<std::string> { "OK" });
    const auto& cfg = engine.config(Direction::Down);
    EXPECT_TRUE(cfg.burst);
    EXPECT_TRUE(cfg.reorder);
    EXPECT_TRUE(cfg.rate);
    EXPECT_EQ(cfg.reorder_every_nth, 10u);
    EXPECT_DOUBLE_EQ(cfg.rate_bytes_per_sec, 400000.0);
}

TEST_F(HandlerFixture, ErrPathsKeepHandlerUsable)
{
    const std::vector<std::string> bad_lines {
        "",
        "bogus",
        "set",
        "set sideways loss 0.1",
        "set down loss",
        "set down loss 1.5",
        "set down loss -0.1",
        "set down loss abc",
        "set down loss 0.1 extra",
        "set down burst 0.3 0",
        "set down delay -1",
        "set down reorder 0 10",
        "set down rate 0",
        "set down nosuchmodel 1",
        "ramp down delay 0 50 0",
        "ramp down nosuch 0 50 10",
        "clear",
        "clear both",
        "stats extra",
    };
    for (const auto& line : bad_lines) {
        const auto reply = cmd(line);
        if (line.empty()) {
            EXPECT_TRUE(reply.empty()) << line;
            continue;
        }
        ASSERT_EQ(reply.size(), 1u) << line;
        EXPECT_EQ(reply[0].rfind("ERR ", 0), 0u) << line;
    }
    // ERR 之后连接/处理器仍可用。
    EXPECT_EQ(cmd("set down loss 0.2"), std::vector<std::string> { "OK" });
}

TEST_F(HandlerFixture, NonFiniteParametersAreRejectedWithoutMutatingConfig)
{
    const std::vector<std::string> values {
        "nan", "NaN", "inf", "-inf", "infinity", "-infinity", "1e999"
    };
    const std::vector<std::string> commands {
        "set down loss ", "set down dup ", "set down burst 0.5 ", "set down burst ",
        "set down delay ", "set down delay 10 ", "set down reorder 2 ",
        "set down rate ", "ramp down delay nan 10 1", "ramp down delay 0 inf 1",
        "ramp down delay 0 10 nan"
    };
    for (const auto& value : values) {
        for (const auto& prefix : commands) {
            const auto line = prefix + value;
            SCOPED_TRACE(line);
            const auto reply = cmd(line);
            ASSERT_EQ(reply.size(), 1u);
            EXPECT_EQ(reply[0].rfind("ERR ", 0), 0u);
        }
    }
    const auto& cfg = engine.config(Direction::Down);
    EXPECT_DOUBLE_EQ(cfg.loss_p, 0.0);
    EXPECT_DOUBLE_EQ(cfg.dup_p, 0.0);
    EXPECT_FALSE(cfg.burst);
    EXPECT_FALSE(cfg.ramp);
    EXPECT_FALSE(cfg.reorder);
    EXPECT_FALSE(cfg.rate);
    EXPECT_EQ(cmd("set down loss 0.25"), std::vector<std::string> { "OK" });
}

TEST_F(HandlerFixture, ExtremeFiniteParametersAreRejectedWithoutMutation)
{
    const std::vector<std::string> bad_lines {
        "set down burst 0.5 1e308",
        "set down delay 1e308",
        "set down delay 60000 1",
        "set down delay 10 1e308",
        "set down reorder 2 1e308",
        "set down rate 1e308",
        "set down rate 5e-324",
        "ramp down delay -1 10 1",
        "ramp down delay 0 1e308 1",
        "ramp down delay 0 10 1e308"
    };
    for (const auto& line : bad_lines) {
        SCOPED_TRACE(line);
        const auto reply = cmd(line);
        ASSERT_EQ(reply.size(), 1u);
        EXPECT_EQ(reply[0].rfind("ERR ", 0), 0u);
    }
    EXPECT_DOUBLE_EQ(engine.config(Direction::Down).delay_base_ms, 0.0);
    EXPECT_FALSE(engine.config(Direction::Down).burst);
    EXPECT_FALSE(engine.config(Direction::Down).rate);
    EXPECT_FALSE(engine.config(Direction::Down).ramp);

    EXPECT_EQ(cmd("set down delay 60000"), std::vector<std::string> { "OK" });
    EXPECT_EQ(cmd("set down rate 1000000000"), std::vector<std::string> { "OK" });
    EXPECT_EQ(cmd("set down rate 1"), std::vector<std::string> { "OK" });
}

TEST_F(HandlerFixture, NonFiniteNowIsRejected)
{
    EXPECT_EQ(cmd("stats", std::numeric_limits<double>::quiet_NaN())[0].rfind("ERR ", 0), 0u);
    EXPECT_EQ(cmd("stats", std::numeric_limits<double>::infinity())[0].rfind("ERR ", 0), 0u);
    EXPECT_EQ(reset_calls, 0);
}

TEST_F(HandlerFixture, StatsTwoJsonLines)
{
    engine.process(Direction::Down, 1, 100, 0.0);
    const auto reply = cmd("stats");
    ASSERT_EQ(reply.size(), 2u);
    EXPECT_NE(reply[0].find(R"("dir":"down")"), std::string::npos);
    EXPECT_NE(reply[0].find(R"("rx":1)"), std::string::npos);
    EXPECT_NE(reply[1].find(R"("dir":"up")"), std::string::npos);
}

TEST_F(HandlerFixture, ClearAndReset)
{
    cmd("set down loss 1");
    engine.process(Direction::Down, 1, 100, 0.0);
    EXPECT_EQ(cmd("clear down"), std::vector<std::string> { "OK" });
    EXPECT_DOUBLE_EQ(engine.config(Direction::Down).loss_p, 0.0);
    EXPECT_EQ(engine.counters(Direction::Down).rx, 1u); // clear 不清计数
    ASSERT_EQ(cleared.size(), 1u);
    EXPECT_EQ(cleared[0], Direction::Down);

    EXPECT_EQ(cmd("reset"), std::vector<std::string> { "OK" });
    EXPECT_EQ(engine.counters(Direction::Down).rx, 0u);
    EXPECT_EQ(reset_calls, 1);
}

TEST_F(HandlerFixture, RateChangeAndClearDiscardQueuedIds)
{
    cmd("set down rate 10000");
    for (std::uint64_t i = 1; i <= 15; ++i) {
        engine.process(Direction::Down, i, 1000, 0.0);
    }
    // 10 包立即放行，5 包排队。改速率应丢弃排队包并通知 relay。
    EXPECT_EQ(cmd("set down rate 20000"), std::vector<std::string> { "OK" });
    ASSERT_EQ(discarded.size(), 5u);
    EXPECT_EQ(discarded[0], 11u);
    EXPECT_EQ(discarded[4], 15u);

    discarded.clear();
    for (std::uint64_t i = 16; i <= 40; ++i) {
        engine.process(Direction::Down, i, 1000, 0.0);
    }
    EXPECT_EQ(cmd("clear down"), std::vector<std::string> { "OK" });
    EXPECT_FALSE(discarded.empty());

    discarded.clear();
    cmd("set down rate 10000");
    for (std::uint64_t i = 41; i <= 52; ++i) {
        engine.process(Direction::Down, i, 1000, 0.0);
    }
    EXPECT_EQ(cmd("reset"), std::vector<std::string> { "OK" });
    EXPECT_EQ(discarded.size(), 2u); // 满桶放行 10 包，2 包排队被 reset 丢弃
    EXPECT_EQ(reset_calls, 1);
}

TEST_F(HandlerFixture, RampSetsCurrentDelay)
{
    cmd("ramp down delay 0 50 10", 1000.0);
    EXPECT_DOUBLE_EQ(engine.current_delay_ms(Direction::Down, 1000.0), 0.0);
    EXPECT_DOUBLE_EQ(engine.current_delay_ms(Direction::Down, 6000.0), 25.0);
    EXPECT_DOUBLE_EQ(engine.current_delay_ms(Direction::Down, 11000.0), 50.0);
}

TEST_F(ControlFixture, SessionLimitRejectsExcessAndReleasesClosedSlots)
{
    std::vector<tcp::socket> held;
    for (std::size_t i = 0; i < kMaxControlSessions; ++i) {
        auto socket = connect();
        asio::error_code ec;
        asio::write(socket, asio::buffer(std::string("stats\n")), ec);
        ASSERT_FALSE(ec) << ec.message();
        std::string acc;
        ASSERT_TRUE(read_lines(socket, 2, acc)) << "session " << i;
        held.push_back(std::move(socket));
    }

    auto excess = connect();
    asio::error_code ec;
    asio::write(excess, asio::buffer(std::string("stats\n")), ec);
    std::string ignored;
    ASSERT_TRUE(read_until_peer_close(excess, ignored));

    held.front().close();
    bool replacement_ready = false;
    for (int attempt = 0; attempt < 100 && !replacement_ready; ++attempt) {
        try {
            auto replacement = connect();
            asio::error_code write_ec;
            asio::write(replacement, asio::buffer(std::string("stats\n")), write_ec);
            std::string acc;
            if (!write_ec && read_lines(replacement, 2, acc)) {
                replacement_ready = true;
            }
        } catch (const asio::system_error&) {
            // accept 与旧连接 EOF 回调的先后可能造成短暂拒绝，下一轮重试。
        }
        if (!replacement_ready) {
            std::this_thread::sleep_for(10ms);
        }
    }
    EXPECT_TRUE(replacement_ready);
}

TEST_F(ControlFixture, OversizedLineClosesOnlyOffendingSession)
{
    auto socket = connect();
    const std::string flood = std::string(kMaxControlLineBytes + 1, 'x') + "\nstats\n";
    asio::error_code ec;
    asio::write(socket, asio::buffer(flood), ec);
    std::string ignored;
    EXPECT_TRUE(read_until_peer_close(socket, ignored));
    EXPECT_EQ(ctl_cmd("stats", 2).size(), 2u);
}

TEST_F(ControlFixture, LineLimitAcceptsLfAndCrLf)
{
    const std::string line = std::string(kMaxControlLineBytes - 5, ' ') + "stats";
    for (const std::string ending : { "\n", "\r\n" }) {
        auto socket = connect();
        asio::error_code ec;
        asio::write(socket, asio::buffer(line + ending), ec);
        ASSERT_FALSE(ec) << ec.message();
        std::string acc;
        EXPECT_TRUE(read_lines(socket, 2, acc)) << ending.size();
    }
}

TEST_F(ControlFixture, SlowReaderPausesCommandsThenResumesBelowLowWater)
{
    constexpr std::size_t command_count = 100000;
    tcp::socket socket(io);
    asio::error_code buffer_ec;
    socket.set_option(asio::socket_base::receive_buffer_size(8192), buffer_ec);
    socket.connect(endpoint());
    auto commands = std::make_shared<std::string>();
    commands->reserve(command_count * 6);
    for (std::size_t i = 0; i < command_count; ++i) {
        *commands += "reset\n";
    }
    struct WriteState {
        std::atomic<bool> done { false };
        std::atomic<bool> ok { false };
    } write_state;
    set_send_timeout(socket, 15000);
    const auto native_socket = socket.native_handle();
    std::thread writer([&, native_socket, commands] {
        write_state.ok = send_all_native(native_socket, commands->data(), commands->size());
        write_state.done = true;
    });

    const std::size_t pause_threshold = kControlReplyHighWaterBytes / 3 + 4;
    {
        std::unique_lock lock(reset_mutex);
        EXPECT_TRUE(reset_cv.wait_for(lock, 3s, [&] { return resets.load() >= pause_threshold; }));
    }
    // 等内核发送缓冲也排空，确认处理计数稳定且仍有命令未处理。
    std::size_t paused_at = resets.load();
    for (int round = 0; round < 20; ++round) {
        std::unique_lock lock(reset_mutex);
        if (!reset_cv.wait_for(lock, 100ms, [&] { return resets.load() > paused_at; })) {
            break;
        }
        paused_at = resets.load();
    }
    EXPECT_GT(paused_at, 0u);
    EXPECT_LT(paused_at, command_count);

    std::string acc;
    set_recv_timeout(socket, 15000);
    std::array<char, 4096> buf { };
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    std::size_t received_lines = 0;
    bool read_ok = true;
    while (received_lines < command_count && std::chrono::steady_clock::now() < deadline) {
        asio::error_code ec;
        const std::size_t n = socket.read_some(asio::buffer(buf), ec);
        if (ec) {
            read_ok = false;
            break;
        }
        acc.append(buf.data(), n);
        received_lines += static_cast<std::size_t>(std::count(buf.begin(), buf.begin() + n, '\n'));
    }
    socket.close(); // 解除 writer 在发送超时/失败路径上的阻塞
    writer.join();
    EXPECT_TRUE(write_state.done);
    EXPECT_TRUE(write_state.ok);
    EXPECT_TRUE(read_ok);
    EXPECT_EQ(received_lines, command_count);
    EXPECT_EQ(resets.load(), command_count);
}

#ifdef _WIN32
TEST(ProcessLaunchTest, WindowsCommandLineQuotingKeepsPathLiteral)
{
    EXPECT_EQ(quote_windows_arg(LR"(C:\build dir\tool.exe)"), LR"("C:\build dir\tool.exe")");
    EXPECT_EQ(quote_windows_arg(LR"(C:\build dir\tool&name.exe)"), LR"("C:\build dir\tool&name.exe")");
    EXPECT_EQ(quote_windows_arg(LR"(C:\trail\)"), LR"("C:\trail\\")");
    EXPECT_EQ(quote_windows_arg(LR"(C:\a\"b)"), LR"("C:\a\\\"b")");
}
#endif

TEST(CliNumberTest, NonFiniteInitialParametersExitWithUsageError)
{
    const std::vector<std::string> values { "nan", "NaN", "inf", "-inf", "infinity", "-infinity", "1e999" };
    const std::vector<std::vector<std::string>> options {
        { "--down-loss" }, { "--up-dup" }, { "--down-burst", "0.5" }, { "--down-burst" },
        { "--down-delay" }, { "--down-delay", "10" }, { "--up-reorder", "2" },
        { "--down-rate" }, { "--up-rate" }
    };
    for (const auto& value : values) {
        for (const auto& option : options) {
            std::vector<std::string> args { "--listen-port", "0", "--upstream-port", "9" };
            args.insert(args.end(), option.begin(), option.end());
            args.push_back(value);
            SCOPED_TRACE(value + " after " + option.front());
            const auto result = run_process(AQUA_UDP_IMPAIR_EXE, args);
            ASSERT_TRUE(result.has_value());
            EXPECT_EQ(*result, 2);
        }
    }
}

TEST(CliNumberTest, ExtremeFiniteDurationsAndRatesExitWithUsageError)
{
    const std::vector<std::vector<std::string>> options {
        { "--down-burst", "0.5", "1e308" },
        { "--down-delay", "1e308" },
        { "--down-delay", "60000", "1" },
        { "--up-reorder", "2", "1e308" },
        { "--down-rate", "1e308" },
        { "--down-rate", "5e-324" }
    };
    for (const auto& option : options) {
        std::vector<std::string> args { "--listen-port", "0", "--upstream-port", "9" };
        args.insert(args.end(), option.begin(), option.end());
        SCOPED_TRACE(option.front());
        const auto result = run_process(AQUA_UDP_IMPAIR_EXE, args);
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(*result, 2);
    }
}

TEST(CliNumberTest, ShellMetacharactersRemainLiteralArguments)
{
    for (const std::string value : { "nan&exit 0", "nan;exit 0", "nan|exit 0", "nan && exit 0" }) {
        SCOPED_TRACE(value);
        const auto result = run_process(AQUA_UDP_IMPAIR_EXE,
            { "--listen-port", "0", "--upstream-port", "9", "--down-loss", value });
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(*result, 2);
    }
}

} // namespace
