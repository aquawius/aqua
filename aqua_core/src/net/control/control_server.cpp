#include "aqua/net/control/control_server.h"

#include "aqua/audio/audio_format.h"
#include "aqua/logger/logger.h"
#include "aqua/net/address/address_utils.h"
#include <algorithm>
#include <chrono>

#include <utility>

namespace aqua::net {

namespace {

    [[nodiscard]] bool family_matches_slot(std::size_t slot, const asio::ip::address& address) noexcept
    {
        return (slot == 0) ? address.is_v4() : address.is_v6();
    }

} // namespace

// 一条控制连接：读帧 → 交给 server 处理 → 写回复 → 再挂读。
// 只在 run() 的线程里被访问；shared_ptr 保证回调期间存活。
class ControlServer::Connection final : public std::enable_shared_from_this<Connection> {
public:
    Connection(asio::ip::tcp::socket socket, net::IpFamily family, ControlServer& owner)
        : socket_(std::move(socket))
        , handshake_timer_(socket_.get_executor())
        , family_(family)
        , owner_(owner)
    {
        owner_.active_connections_.fetch_add(1, std::memory_order_acq_rel);
    }

    void start()
    {
        std::error_code ec;
        const auto peer = socket_.remote_endpoint(ec);
        if (!ec) {
            log_debug_fmt("event=control.accept peer=\"{}\" family={}",
                aqua::log_quote(format_host_port(peer.address().to_string(), peer.port())),
                family_ == net::IpFamily::V6 ? "v6" : "v4");
        }
        auto self = shared_from_this();
        arm_watchdog(owner_.config_.handshake_timeout, true);
        read_header();
    }

    [[nodiscard]] net::IpFamily family() const noexcept { return family_; }

    // 最近一次 Connect 建立的会话（Disconnect 后清空；仅诊断用）。
    std::uint32_t session_id = 0;

    void complete_handshake() noexcept
    {
        if (!handshake_complete_) {
            handshake_complete_ = true;
            // 握手成功后换成**空闲看门狗**：连接不再可以永久空闲（否则 64 条连接
            // 的槽位会被"发一次 Connect 就不说话"的对端长期占满）。此后每读到一个
            // 帧头都会重装（重装点在 read_header，不等 body），所以健康连接（1s
            // keepalive）永远不会触发。
            arm_watchdog(owner_.config_.idle_timeout, false);
        }
    }

    void send(std::vector<std::byte> wire)
    {
        bool close_after = false;
        if (wire.empty()) {
            // 编码失败（detail 超 kMaxDetailBytes / server_can 超 kMaxServerCanEntries）。
            // 不能静默重新挂读：客户端在等回复，服务端却在等下一帧，"严格交替"被打破，
            // 客户端只会等到 deadline 报 IoFailed，而服务端继续读一条已经错位的流。
            // 回一个短固定 detail 的 Error 再断开——这个 detail 一定编得出来。
            ErrorMessage error;
            error.status = StatusCode::Internal;
            error.detail = "response too large";
            wire = encode_message(error);
            close_after = true;
            if (wire.empty()) {
                close();
                return;
            }
        }
        auto self = shared_from_this();
        auto buffer = std::make_shared<std::vector<std::byte>>(std::move(wire));
        asio::async_write(socket_, asio::buffer(buffer->data(), buffer->size()),
            [self, buffer, close_after](std::error_code ec, std::size_t) {
                if (ec) {
                    self->close();
                    return;
                }
                if (close_after) {
                    self->close();
                    return;
                }
                // 回复写完才重新挂读：同一连接上永远只有一个在途写。
                self->read_header();
            });
    }

    void close() noexcept
    {
        if (!closed_) {
            closed_ = true;
            std::error_code ignored_timer;
            handshake_timer_.cancel(ignored_timer);
            owner_.on_connection_closed();
            log_debug_fmt("event=control.connection_closed family={} session=0x{:08X}",
                family_ == net::IpFamily::V6 ? "v6" : "v4", session_id);
        }
        std::error_code ignored;
        socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
        socket_.close(ignored);
    }

private:
    // 连接级看门狗：握手前是 handshake_timeout，握手后是 idle_timeout。同一个
    // steady_timer 复用；重装（expires_after）使上一次等待以 operation_aborted
    // 完成，回调按 ec 忽略。noexcept：调用点在握手完成 noexcept 路径上。
    void arm_watchdog(std::chrono::milliseconds timeout, bool handshake_phase) noexcept
    {
        if (closed_) {
            return;
        }
        try {
            handshake_timer_.expires_after(timeout);
            auto self = shared_from_this();
            handshake_timer_.async_wait([self, handshake_phase](const std::error_code& ec) {
                if (ec) {
                    return; // 重装或 close() 导致的取消
                }
                // 字面量事件名（日志契约：event=<domain>.<action> 必须可 grep）。
                if (handshake_phase) {
                    log_warn("event=control.handshake_timeout");
                } else {
                    log_warn("event=control.idle_timeout");
                }
                self->close();
            });
        } catch (...) {
            // 定时器装不上（executor 已停/bad_alloc）：不阻断连接，退化为无看门狗。
            log_debug("event=control.watchdog_arm_failed");
        }
    }

    void read_header()
    {
        auto self = shared_from_this();
        asio::async_read(socket_, asio::buffer(header_.data(), header_.size()),
            [self](std::error_code ec, std::size_t) {
                if (ec) {
                    self->close();
                    return;
                }
                const auto header = parse_header(std::span<const std::byte, kFrameHeaderBytes>(
                    self->header_.data(), kFrameHeaderBytes));
                if (!header) {
                    // 帧头非法：我们连"对端在说什么"都不知道，只能断——回 Error 反而
                    // 会把一条已经错位的流继续读下去。
                    self->close();
                    return;
                }
                // 一帧到达即视为"活着"：重装空闲看门狗（握手前不重装，免得垃圾帧
                // 无限延长握手窗口）。
                if (self->handshake_complete_) {
                    self->arm_watchdog(self->owner_.config_.idle_timeout, false);
                }
                if (header->body_len == 0) {
                    self->dispatch_frame(header->type, { });
                    return;
                }
                self->read_body(header->type, header->body_len);
            });
    }

    void read_body(MessageType type, std::uint32_t length)
    {
        auto self = shared_from_this();
        asio::async_read(socket_, asio::buffer(body_.data(), length),
            [self, type](std::error_code ec, std::size_t transferred) {
                if (ec) {
                    self->close();
                    return;
                }
                self->dispatch_frame(type,
                    std::span<const std::byte>(self->body_.data(), transferred));
            });
    }

    // handle_frame 是完成回调里唯一跑用户代码的地方，而它分配（std::format、
    // ack.detail 的 std::string 赋值、create_session 的 name 拷贝、encode_message 的
    // vector）。逃出回调的异常会被 asio 抛给 io_context::run() 的调用方——那是
    // control_thread_ 的 jthread 函数体，逃出去就是 std::terminate，整个服务端进程
    // 消失、所有客户端同时断连。一条连接出错只该关掉这一条。
    void dispatch_frame(MessageType type, std::span<const std::byte> body) noexcept
    {
        try {
            owner_.handle_frame(shared_from_this(), type, body);
        } catch (...) {
            // 只打字面量（与 arm_watchdog 的兜底同口径）：丢一条日志可以接受，
            // 在 OOM 现场再格式化一次把进程带走不行。
            log_error("event=control.frame_handler_failed");
            close();
        }
    }

    asio::ip::tcp::socket socket_;
    asio::steady_timer handshake_timer_;
    net::IpFamily family_;
    bool closed_ = false;
    bool handshake_complete_ = false;
    ControlServer& owner_;
    std::array<std::byte, kFrameHeaderBytes> header_ { };
    std::array<std::byte, kMaxBodyBytes> body_ { };
};

ControlServer::ControlServer(session::SessionManager& sessions, ControlServerConfig config)
    : sessions_(sessions)
    , config_(std::move(config))
{
}

ControlServer::~ControlServer()
{
    shutdown();
    close_all();
}

bool ControlServer::serves(net::IpFamily family) const noexcept
{
    if (family == net::IpFamily::V4) {
        return serving_[0];
    }
    if (family == net::IpFamily::V6) {
        return serving_[1];
    }
    return false;
}

void ControlServer::set_test_pre_bind_session(TestPreBindSession hook)
{
    const std::lock_guard lock(test_pre_bind_mutex_);
    test_pre_bind_session_ = std::move(hook);
}

std::expected<void, ControlError> ControlServer::start()
{
    if (started_.exchange(true, std::memory_order_acq_rel)) {
        return std::unexpected(ControlError::AlreadyStarted);
    }
    const auto fail = [this](ControlError error) {
        close_all();
        started_.store(false, std::memory_order_release);
        return std::unexpected(error);
    };

    if (config_.udp_port == 0) {
        log_error("event=control.config_rejected reason=udp_port_zero");
        return fail(ControlError::InvalidConfig);
    }
    if (!config_.profile.is_valid()) {
        log_error("event=control.config_rejected reason=stream_profile_invalid");
        return fail(ControlError::InvalidConfig);
    }
    if (config_.ipv4.empty() && config_.ipv6.empty()) {
        log_error("event=control.config_rejected reason=no_family");
        return fail(ControlError::InvalidConfig);
    }

    std::uint16_t port = config_.tcp_port;
    for (std::size_t slot = 0; slot < 2; ++slot) {
        const std::string& ip = (slot == 0) ? config_.ipv4 : config_.ipv6;
        if (ip.empty()) {
            continue;
        }
        std::error_code ec;
        const auto address = asio::ip::make_address(ip, ec);
        if (ec || !family_matches_slot(slot, address)) {
            log_error_fmt("event=control.config_rejected reason=invalid_listen_address address=\"{}\" family=ipv{}", aqua::log_quote(ip),
                slot == 0 ? 4 : 6);
            return fail(ControlError::InvalidConfig);
        }
        const asio::ip::tcp::endpoint endpoint(address, port);
        asio::ip::tcp::acceptor acceptor(ioc_);
        acceptor.open(endpoint.protocol(), ec);
        if (!ec && slot == 1) {
            // INV-A 的对应物：v6 监听器只服务 v6，::ffff: 映射地址永不进入系统。
            acceptor.set_option(asio::ip::v6_only(true), ec);
        }
        if (!ec) {
            acceptor.set_option(asio::ip::tcp::acceptor::reuse_address(true), ec);
        }
        if (!ec) {
            acceptor.bind(endpoint, ec);
        }
        if (!ec) {
            acceptor.listen(asio::socket_base::max_listen_connections, ec);
        }
        if (ec) {
            log_error_fmt("event=control.listen_failed address=\"{}:{}\" err=\"{}\"", aqua::log_quote(ip), port, aqua::log_quote(aqua::format_system_error_message(ec)));
            return fail(ControlError::BindFailed);
        }
        if (port == 0) {
            port = acceptor.local_endpoint(ec).port();
            if (ec || port == 0) {
                log_error_fmt("event=control.bind_failed stage=assigned_port err=\"{}\"", aqua::log_quote(aqua::format_system_error_message(ec)));
                return fail(ControlError::BindFailed);
            }
        }
        log_info_fmt("event=control.listening address=\"{}:{}\"", aqua::log_quote(ip), port);
        acceptors_[slot].emplace(std::move(acceptor));
        serving_[slot] = true;
        accept_on(slot);
    }

    bound_port_.store(port, std::memory_order_release);
    stopping_.store(false, std::memory_order_release);
    return { };
}

void ControlServer::accept_on(std::size_t slot)
{
    if (stopping_.load(std::memory_order_acquire) || !acceptors_[slot]) {
        return;
    }
    acceptors_[slot]->async_accept(
        [this, slot](std::error_code ec, asio::ip::tcp::socket socket) {
            if (stopping_.load(std::memory_order_acquire)) {
                return;
            }
            if (ec) {
                if (ec != asio::error::operation_aborted) {
                    log_warn_fmt("event=control.accept_failed err=\"{}\"", aqua::log_quote(aqua::format_system_error_message(ec)));
                    accept_on(slot); // 单次失败不终止 listener
                }
                return;
            }
            // 族由监听器决定：不接受任何地址解析。
            if (active_connections_.load(std::memory_order_acquire) >= config_.max_connections) {
                log_warn_fmt("event=control.connection_limit limit={}", config_.max_connections);
                std::error_code ignored;
                socket.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
                socket.close(ignored);
                accept_on(slot);
                return;
            }
            const auto family = (slot == 0) ? net::IpFamily::V4 : net::IpFamily::V6;
            std::make_shared<Connection>(std::move(socket), family, *this)->start();
            accept_on(slot);
        });
}

namespace {

    [[nodiscard]] constexpr bool is_known_codec(audio::MediaCodecKind codec) noexcept
    {
        return codec == audio::MediaCodecKind::Pcm || codec == audio::MediaCodecKind::Opus;
    }

    // 会话 profile → 流身份。打包时长由 F 反算（微秒，四舍五入）。
    StreamKey stream_key_from_profile(const session::StreamProfile& profile) noexcept
    {
        StreamKey key;
        key.codec = profile.codec;
        key.encoding = profile.format.encoding;
        key.sample_rate = profile.format.sample_rate;
        key.channels = profile.format.channels;
        key.packet_us = profile.format.sample_rate > 0
            ? audio::duration_us_for_frames(profile.packet_frames, profile.format.sample_rate)
            : 0;
        return key;
    }

    std::string describe_session_key(const StreamKey& key)
    {
        return std::format("{} {} Hz {}ch {} ms", key.codec == audio::MediaCodecKind::Opus ? "opus" : "pcm",
            key.sample_rate, key.channels, static_cast<double>(key.packet_us) / 1000.0);
    }

    // 请求里的 0 = "不指定"。客户端在握手前并不知道服务端的采样率/声道/帧数，
    // 它只能表达"我想要 Opus"这类意图；具体几何由服务端用会话配置补齐。
    //
    // 打包时长的补齐分两种：
    //   - 请求的 codec 与会话相同：沿用**会话实际时长**（它可能来自显式 F，
    //     不能拿 per-codec 默认值覆盖）；
    //   - 请求了另一种 codec 且没给时长：取该 codec 自己的默认时长（per-stream
    //     能力允许时）。会话仍是 default_codec/default 时长，不被这条请求改写。
    StreamKey resolve_against_session(const WireStreamKey& wire, const StreamKey& session,
        const ServerCapabilities& caps)
    {
        StreamKey key = session;
        if (wire.codec != 0) {
            key.codec = static_cast<audio::MediaCodecKind>(wire.codec - 1);
        }
        if (wire.encoding != 0) {
            key.encoding = static_cast<audio::AudioEncoding>(wire.encoding);
        }
        if (wire.sample_rate != 0) {
            key.sample_rate = wire.sample_rate;
        }
        if (wire.channels != 0) {
            key.channels = wire.channels;
        }
        if (wire.packet_us != 0) {
            key.packet_us = wire.packet_us;
        } else if (key.codec != session.codec && caps.per_stream_packet_duration) {
            key.packet_us = caps.default_packet_us(key.codec);
        }
        if (wire.opus_bitrate_kbps != 0) {
            key.opus_bitrate_kbps = wire.opus_bitrate_kbps;
        }
        // Opus 必须有一个具体码率：0（客户端不表态）由服务端补默认值，
        // 而不是当成非法值拒绝——客户端根本无从知道该报多少。
        if (key.codec == audio::MediaCodecKind::Opus && key.opus_bitrate_kbps == 0) {
            key.opus_bitrate_kbps = caps.default_opus_bitrate_kbps;
        }
        return key;
    }

    struct SessionServeRejection {
        StreamReject reject = StreamReject::None;
        std::string detail;
    };

    // 一条候选流为什么不能由当前会话提供。检查顺序固定：
    //   未知 codec → 采样率 → 声道 → 编码 → Opus 帧长 →（仅 per-stream 关闭时）帧几何。
    // 顺序很重要：PCM 来自 Opus 会话本身是合法的直通方向，不能因为 codec 不同就报
    // CodecUnsupported；它只应在位深/采样率/声道等真实约束不匹配时失败。
    [[nodiscard]] std::optional<SessionServeRejection> session_serve_rejection(
        const StreamKey& key, const StreamKey& session_key,
        const session::StreamProfile& profile, bool per_stream_duration)
    {
        if (!is_known_codec(key.codec)) {
            return SessionServeRejection { StreamReject::CodecUnsupported,
                std::format("unknown codec {} (only pcm/opus are negotiable)",
                    static_cast<int>(std::to_underlying(key.codec))) };
        }
        if (key.sample_rate != session_key.sample_rate) {
            return SessionServeRejection { StreamReject::RateUnsupported,
                std::format("sample rate {} Hz differs from the session's {} Hz",
                    key.sample_rate, session_key.sample_rate) };
        }
        if (key.channels != session_key.channels) {
            return SessionServeRejection { StreamReject::ChannelsUnsupported,
                std::format("channels {} differs from the session's {}",
                    key.channels, session_key.channels) };
        }

        const auto frames_for = [](const StreamKey& value) {
            return audio::frame_count_for_duration(
                audio::AudioFormat { value.encoding, value.channels, value.sample_rate },
                static_cast<double>(value.packet_us) / 1000.0);
        };
        if (key.codec == session_key.codec || key.codec == audio::MediaCodecKind::Pcm) {
            // 同 codec 或 PCM-from-Opus：PCM 直通不做位深转换，编码必须与会话一致。
            if (key.encoding != session_key.encoding) {
                return SessionServeRejection { StreamReject::CodecUnsupported,
                    std::format(
                        "pcm stream encoding {} differs from the session encoding {} (no bit-depth conversion)",
                        static_cast<int>(std::to_underlying(key.encoding)),
                        static_cast<int>(std::to_underlying(session_key.encoding))) };
            }
        } else {
            // Opus-from-non-Opus：编码器吃的是会话的 PCM 样本，只接受 s16/f32；
            // 请求键声明的 Opus 输入编码也必须在同一白名单里。
            if (session_key.encoding != audio::AudioEncoding::PCM_S16LE
                && session_key.encoding != audio::AudioEncoding::PCM_F32LE) {
                return SessionServeRejection { StreamReject::CodecUnsupported,
                    std::format("opus needs s16/f32 session input, but the session encoding is {}",
                        static_cast<int>(std::to_underlying(session_key.encoding))) };
            }
            if (key.encoding != audio::AudioEncoding::PCM_S16LE
                && key.encoding != audio::AudioEncoding::PCM_F32LE) {
                return SessionServeRejection { StreamReject::CodecUnsupported,
                    std::format("opus input must be s16 or f32, not encoding {}",
                        static_cast<int>(std::to_underlying(key.encoding))) };
            }
        }

        if (key.codec == audio::MediaCodecKind::Opus) {
            const auto frames = frames_for(key);
            if (!session::StreamProfile::is_valid_opus_frame_count(frames)) {
                return SessionServeRejection { StreamReject::PacketDurationUnsupported,
                    std::format("opus accepts 2.5/5/10/20 ms only; {:.3f} ms at {} Hz is {} frames",
                        static_cast<double>(key.packet_us) / 1000.0, key.sample_rate, frames) };
            }
        }

        // 帧几何比较只在**不支持逐流打包时长**时适用；块环模式下每条流按自己的
        // F 切帧，跨 codec/跨时长都是合法请求。
        if (!per_stream_duration) {
            // 按**帧数**比较，不按微秒：44.1 kHz 上请求 5 ms 与 4989 µs 折算后都是
            // 220 帧，是同一件事；按 µs 比会把它们判成两种几何。
            if (frames_for(key) != profile.packet_frames) {
                return SessionServeRejection { StreamReject::PacketDurationUnsupported,
                    std::format(
                        "per-stream packet duration is off; a second stream must keep the session geometry of {} frames",
                        profile.packet_frames) };
            }
        }
        return std::nullopt;
    }

    // 裁决：请求可以是"会话自己那条"，也可以是**换 codec / 换打包时长**的第二条。
    //
    // 块环让每条流按自己的 F 切帧（per_stream_packet_duration=true），所以 codec 与
    // 打包时长都可以不同；采样率/声道仍必须与会话一致。换 codec 的两种方向都要支持：
    // PCM 直通、Opus 重编码；codec 相同则沿用会话实际时长。
    NegotiationOutcome negotiate_session_stream(StreamTable& table,
        const session::StreamProfile& profile, const ConnectRequest& request)
    {
        const StreamKey session_key = stream_key_from_profile(profile);
        const auto& caps = table.capabilities();
        const bool per_stream_duration = caps.per_stream_packet_duration;

        const auto accept = [&](const StreamKey& key, std::size_t chosen) {
            NegotiationOutcome out;
            out.chosen = chosen;
            const auto join = table.join(key);
            out.reject = join.reject;
            out.entry = join.entry;
            out.reused = join.reused;
            if (!out.ok()) {
                // join 已经校验过这个键；它的 detail 比枚举名更能说明"为什么不行"
                // （例如 Opus 3 ms 的产品档位限制）。
                out.detail = join.detail.empty()
                    ? std::format("cannot add this stream: {}", stream_reject_name(out.reject))
                    : join.detail;
            }
            return out;
        };

        // desired 先试，再按 acceptable 退让；0 字段用会话配置补齐后再判定。
        // 一个候选的 join 失败（例如流表已满）**不是终态**：后面的 acceptable 可能
        // 命中一条可复用的已有流。只有全部候选都失败时才用第一个失败原因报告。
        struct FirstFailure {
            StreamReject reject = StreamReject::None;
            std::string detail;
        };
        std::optional<FirstFailure> first_failure;
        const auto record_failure = [&first_failure](StreamReject reject, std::string detail) {
            if (!first_failure) {
                first_failure = FirstFailure { reject, std::move(detail) };
            }
        };
        const auto try_wire = [&](const WireStreamKey& wire, std::size_t chosen)
            -> std::optional<NegotiationOutcome> {
            const StreamKey key = resolve_against_session(wire, session_key, caps);
            if (const auto rejection
                = session_serve_rejection(key, session_key, profile, per_stream_duration)) {
                record_failure(rejection->reject, rejection->detail);
                return std::nullopt;
            }
            auto outcome = accept(key, chosen);
            if (outcome.ok()) {
                return outcome;
            }
            record_failure(outcome.reject, outcome.detail);
            return std::nullopt;
        };
        if (const auto outcome = try_wire(request.desired, 0)) {
            return *outcome;
        }
        for (std::size_t i = 0; i < request.acceptable.size(); ++i) {
            if (const auto outcome = try_wire(request.acceptable[i], i + 1)) {
                return *outcome;
            }
        }

        NegotiationOutcome out;
        if (first_failure) {
            out.reject = first_failure->reject;
            out.detail = first_failure->detail;
        } else {
            // 防御：没有 desired/acceptable 且没有失败记录时，仍要给出结构化拒绝。
            out.reject = StreamReject::CodecUnsupported;
            out.detail = "no acceptable stream configuration";
        }
        out.server_can.push_back(describe_session_key(session_key));
        if (caps.allow_opus && session_key.codec != audio::MediaCodecKind::Opus) {
            out.server_can.emplace_back("or opus at 2.5/5/10/20 ms (48 kHz, 1-2 ch)");
        }
        if (caps.allow_pcm && session_key.codec != audio::MediaCodecKind::Pcm) {
            out.server_can.emplace_back("or pcm with the session encoding");
        }
        out.server_can.emplace_back(per_stream_duration
                ? "other streams may change codec and packet duration; rate/channels stay fixed"
                : "other streams may change codec but must keep the session frame geometry");
        return out;
    }

} // namespace

void ControlServer::handle_frame(const std::shared_ptr<Connection>& connection, MessageType type,
    std::span<const std::byte> body)
{
    log_trace_fmt("event=control.message_received type={} session=0x{:08X}", message_type_name(type),
        connection->session_id);
    switch (type) {
    case MessageType::Connect: {
        ConnectRequest request;
        ConnectAck ack;
        if (!decode_message(body, request)) {
            ack.status = StatusCode::InvalidArgument;
            ack.detail = "malformed connect";
        } else if (request.client_name.empty()) {
            ack.status = StatusCode::InvalidArgument;
            ack.detail = "client_name required";
        } else if (connection->session_id != 0
            && sessions_.get_session(connection->session_id).has_value()) {
            // 一条连接只有一个会话。允许第二次 Connect 会让旧 session 与其流引用
            // 失去唯一的释放入口（连接上只记得最后一个 id），直到超时才回收。
            ack.status = StatusCode::InvalidArgument;
            ack.detail = "this connection already has a session; disconnect first";
        } else {
            // 上一轮的会话已被 reaper 回收（流也一并释放了）：把它忘掉，允许重新握手。
            connection->session_id = 0;
            const auto session_id = sessions_.create_session(connection->family(), request.client_name);
            if (!session_id) {
                ack.status = StatusCode::Internal;
                ack.detail = "session id space exhausted";
            } else {
                ack.status = StatusCode::Ok;
                ack.session_id = *session_id;
                ack.udp_port = config_.udp_port;
                ack.format = config_.profile.format;
                ack.frame_count = config_.profile.packet_frames;
                ack.codec = static_cast<std::uint8_t>(std::to_underlying(config_.profile.codec));
                connection->session_id = *session_id;
                // 协商（可选）：单流阶段只有"与会话配置完全相同"的请求可被接受。
                // 请求不匹配时给出结构化原因，而不是连上之后播一段错的音频。
                if (config_.streams != nullptr) {
                    const auto outcome = negotiate_session_stream(*config_.streams,
                        config_.profile, request);
                    if (!outcome.ok()) {
                        ack.status = StatusCode::InvalidArgument;
                        ack.reject_reason = static_cast<std::uint8_t>(outcome.reject);
                        ack.detail = outcome.detail;
                        ack.server_can = outcome.server_can;
                        log_warn_fmt("event=control.connect_rejected peer=\"{}\" reason={} detail=\"{}\"",
                            aqua::log_quote(request.client_name), stream_reject_name(outcome.reject),
                            aqua::log_quote(outcome.detail));
                        sessions_.remove_session(*session_id);
                        connection->session_id = 0;
                        connection->send(encode_message(ack));
                        return;
                    }
                    ack.stream_id = outcome.entry.stream_id;
                    ack.ssrc = outcome.entry.ssrc;
                    // **这条流的** codec，不是会话的：Opus 流的载荷是变长的，客户端要据此
                    // 选解码器并放宽 payload 校验。报错会让它按 PCM 期待定长帧，把每个
                    // Opus 包都当成尺寸不符丢掉（症状：rx 正常、af=0、一直播静音）。
                    ack.codec = static_cast<std::uint8_t>(
                        std::to_underlying(outcome.entry.key.codec));
                    // 帧数也必须报**这条流**的：2 ms 流是 96 帧，不是会话的 240。
                    // 报错会让客户端的播放在错误的帧长上跑（欠载/丢帧全错位）。
                    ack.frame_count = outcome.entry.packet_frames;
                    ack.packet_us = outcome.entry.key.packet_us;
                    ack.opus_bitrate_kbps = outcome.entry.key.opus_bitrate_kbps;
                    TestPreBindSession pre_bind;
                    {
                        const std::lock_guard lock(test_pre_bind_mutex_);
                        pre_bind = test_pre_bind_session_;
                    }
                    if (pre_bind) {
                        pre_bind(*session_id, outcome.entry.stream_id);
                    }
                    // 数据面按它筛选：不绑定的话，这条流的声音会发给所有客户端。
                    if (!sessions_.set_session_stream(*session_id, outcome.entry.stream_id)) {
                        // reaper/另一路径抢先移除了刚创建的 session：不能返回
                        // ConnectAck Ok，否则会留下一条无人拥有的流和空编码。
                        ack.status = StatusCode::Internal;
                        ack.detail = "session expired while binding stream";
                        // 订阅所有权在 join 成功时已转移给本次 Connect。session 是
                        // 在 bind 前被删的，remove_session() 不会再替我们 leave；这里
                        // 必须按本次 outcome 精确回滚一次（复用流也一样）。
                        (void)config_.streams->leave(outcome.entry.stream_id);
                        connection->session_id = 0;
                        connection->send(encode_message(ack));
                        return;
                    }
                }
                connection->complete_handshake();
                log_debug_fmt("event=control.session_created session=0x{:08X} family={} name=\"{}\" caps=0x{:08X} stream=0x{:08X} codec={} frame_count={} packet_us={} bitrate_kbps={}",
                    *session_id, connection->family() == net::IpFamily::V6 ? "v6" : "v4",
                    aqua::log_quote(request.client_name), request.capabilities, ack.stream_id,
                    audio::media_codec_kind_name(
                        static_cast<audio::MediaCodecKind>(ack.codec)),
                    ack.frame_count, ack.packet_us, ack.opus_bitrate_kbps);
            }
        }
        connection->send(encode_message(ack));
        return;
    }
    case MessageType::Disconnect: {
        DisconnectRequest request;
        DisconnectAck ack;
        if (!decode_message(body, request)) {
            ack.status = StatusCode::InvalidArgument;
        } else if (request.session_id != connection->session_id || request.session_id == 0) {
            // 会话归属：连接只能断开自己建立的 session（0 = 无归属，同样拒绝）。
            // 否则同一连接（含接管的 half-dead 连接）可销毁任意 session。
            log_warn_fmt("event=control.disconnect_rejected reason=session_ownership_mismatch session=0x{:08X} connection_session=0x{:08X}",
                request.session_id, connection->session_id);
            ack.status = StatusCode::InvalidArgument;
        } else {
            // 流引用归**被删除的那个 session** 所有。删除与读取绑定必须在
            // SessionManager 内原子完成；若 reaper 抢先删除，这里不会再次 leave。
            const auto removed = sessions_.remove_session(request.session_id);
            if (!removed) {
                log_warn_fmt("event=control.disconnect_unknown session=0x{:08X}",
                    request.session_id);
            } else if (removed->stream_id != 0 && config_.streams != nullptr) {
                (void)config_.streams->leave(removed->stream_id);
            }
            if (connection->session_id == request.session_id) {
                connection->session_id = 0;
            }
            ack.status = StatusCode::Ok;
        }
        connection->send(encode_message(ack));
        return;
    }
    case MessageType::Keepalive: {
        KeepaliveRequest request;
        KeepaliveAck ack;
        if (!decode_message(body, request)) {
            ack.status = StatusCode::InvalidArgument;
        } else if (request.session_id != connection->session_id || request.session_id == 0) {
            // 会话归属：连接只能保活自己建立的 session（0 = 无归属，同样拒绝）。
            // 否则任意连接可借此探测其他 session 的存活（oracle）。
            log_warn_fmt("event=control.keepalive_rejected reason=session_ownership_mismatch session=0x{:08X} connection_session=0x{:08X}",
                request.session_id, connection->session_id);
            ack.status = StatusCode::InvalidArgument;
        } else {
            ack.status = StatusCode::Ok;
            // false = 会话已被 reaper 清理，客户端应停止而不是重试。
            ack.session_valid = sessions_.touch_session_liveness(request.session_id);
        }
        connection->send(encode_message(ack));
        return;
    }
    default: {
        ErrorMessage error;
        error.status = StatusCode::InvalidArgument;
        error.detail = "unexpected message type";
        log_warn_fmt("event=control.unexpected_message type={} family={}",
            static_cast<int>(type), connection->family() == net::IpFamily::V6 ? "v6" : "v4");
        connection->send(encode_message(error));
        return;
    }
    }
}

void ControlServer::run()
{
    if (!started_.load(std::memory_order_acquire)) {
        return;
    }
    try {
        ioc_.run();
    } catch (...) {
        // 最后一道闸。dispatch_frame 已经把帧处理兜住了，走到这里只可能是 asio 自身
        // 或尚未覆盖的回调抛出。控制面就此停摆（客户端连不上），但进程活着，
        // 诊断与优雅关闭路径仍然可用——比 std::terminate 带走整条音频服务好。
        log_error("event=control.io_run_failed");
    }
    close_all();
    log_debug("event=control.io_stopped");
}

void ControlServer::shutdown() noexcept
{
    stopping_.store(true, std::memory_order_release);
    // stop() 让 run() 立刻返回；socket 在 close_all()/析构里关闭。
    ioc_.stop();
}

void ControlServer::on_connection_closed() noexcept
{
    active_connections_.fetch_sub(1, std::memory_order_acq_rel);
}

void ControlServer::close_all() noexcept
{
    for (std::size_t slot = 0; slot < acceptors_.size(); ++slot) {
        if (acceptors_[slot]) {
            std::error_code ignored;
            acceptors_[slot]->close(ignored);
            acceptors_[slot].reset();
        }
        serving_[slot] = false;
    }
    bound_port_.store(0, std::memory_order_release);
}

} // namespace aqua::net
