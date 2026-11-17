#include "relay.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>

namespace aqua::impair {

namespace {

std::chrono::steady_clock::duration ms_to_duration(double ms)
{
    return std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double, std::milli>(ms));
}

} // namespace

Relay::Relay(asio::io_context& io, ImpairEngine& engine, const Clock& clock,
    asio::ip::udp::endpoint upstream, std::uint16_t listen_port)
    : io_(io)
    , engine_(engine)
    , clock_(clock)
    , upstream_(std::move(upstream))
    , socket_(io)
    , drain_timers_ { asio::steady_timer(io), asio::steady_timer(io) }
{
    socket_.open(asio::ip::udp::v4());
    asio::error_code ec;
    socket_.set_option(asio::socket_base::receive_buffer_size(1 << 20), ec);
    socket_.set_option(asio::socket_base::send_buffer_size(1 << 20), ec);
    socket_.bind(asio::ip::udp::endpoint(asio::ip::udp::v4(), listen_port));
    start_receive();
}

std::uint16_t Relay::listen_port() const
{
    return socket_.local_endpoint().port();
}

bool Relay::client_learned() const
{
    return client_learned_;
}

asio::ip::udp::endpoint Relay::client_endpoint() const
{
    return client_;
}

void Relay::start_receive()
{
    socket_.async_receive_from(asio::buffer(rx_buf_), sender_,
        [this](const asio::error_code& ec, std::size_t n) { on_receive(ec, n); });
}

void Relay::on_receive(const asio::error_code& ec, std::size_t n)
{
    if (ec == asio::error::operation_aborted) {
        return;
    }
    if (ec) {
        spdlog::warn("udp receive error: {}", ec.message());
        start_receive();
        return;
    }

    Direction dir;
    if (sender_ == upstream_) {
        dir = Direction::Down;
        if (!client_learned_) {
            if (!warned_no_client_) {
                warned_no_client_ = true;
                spdlog::warn("down packet before client endpoint learned, discarded");
            }
            start_receive();
            return;
        }
    } else {
        dir = Direction::Up;
        if (!client_learned_) {
            client_ = sender_;
            client_learned_ = true;
            spdlog::info("client endpoint learned: {}:{}", client_.address().to_string(), client_.port());
        }
    }

    auto pkt = std::make_shared<const std::vector<std::uint8_t>>(rx_buf_.begin(), rx_buf_.begin() + n);
    const std::uint64_t id = next_id_++;
    const double now = clock_.now_ms();
    pending_.emplace(id, pkt);
    auto events = engine_.process(dir, id, n, now);
    handle_events(dir, events, now);
    arm_drain(dir, now);
    start_receive();
}

void Relay::handle_events(Direction dir, const std::vector<Event>& events, double now_ms)
{
    const asio::ip::udp::endpoint dest = dir == Direction::Down ? client_ : upstream_;
    for (const auto& e : events) {
        const auto it = pending_.find(e.id);
        if (it == pending_.end()) {
            continue; // reset/clear 已释放
        }
        if (e.kind == EventKind::Send) {
            if (e.due_ms <= now_ms) {
                send_packet(dir, it->second, dest);
            } else {
                schedule_send(dir, it->second, dest, e.due_ms - now_ms);
            }
        }
    }
    // 批内事件处理完才释放表项（dup 同 id 有两条事件）；字节由发送回调/timer 的 shared_ptr 保活。
    for (const auto& e : events) {
        pending_.erase(e.id);
    }
}

void Relay::send_packet(Direction dir, std::shared_ptr<const std::vector<std::uint8_t>> pkt,
    asio::ip::udp::endpoint dest)
{
    socket_.async_send_to(asio::buffer(*pkt), dest,
        [this, dir, pkt](const asio::error_code& ec, std::size_t) {
            if (!ec) {
                engine_.note_tx(dir);
            }
        });
}

void Relay::schedule_send(Direction dir, std::shared_ptr<const std::vector<std::uint8_t>> pkt,
    asio::ip::udp::endpoint dest, double delay_ms)
{
    auto timer = std::make_shared<asio::steady_timer>(io_);
    timer->expires_after(ms_to_duration(delay_ms));
    timer->async_wait([this, dir, pkt, dest, timer](const asio::error_code& ec) {
        if (!ec) {
            send_packet(dir, pkt, dest);
        }
    });
}

void Relay::arm_drain(Direction dir, double now_ms)
{
    auto& timer = drain_timers_[static_cast<std::size_t>(dir)];
    timer.cancel();
    const auto hint = engine_.next_drain_ms(dir);
    if (!hint) {
        return;
    }
    timer.expires_after(ms_to_duration(std::max(0.0, *hint - now_ms)));
    timer.async_wait([this, dir](const asio::error_code& ec) {
        if (ec) {
            return;
        }
        const double now = clock_.now_ms();
        auto events = engine_.drain(dir, now);
        handle_events(dir, events, now);
        arm_drain(dir, now);
    });
}

void Relay::discard(const std::vector<std::uint64_t>& ids)
{
    for (const auto id : ids) {
        pending_.erase(id);
    }
}

void Relay::clear_pending()
{
    pending_.clear();
    for (auto& timer : drain_timers_) {
        timer.cancel();
    }
    client_learned_ = false;
    warned_no_client_ = false;
}

} // namespace aqua::impair