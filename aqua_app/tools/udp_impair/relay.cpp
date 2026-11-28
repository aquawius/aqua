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
    const auto generation = generations_[static_cast<std::size_t>(dir)];
    for (const auto& e : events) {
        const auto it = pending_.find(e.id);
        if (it == pending_.end()) {
            continue; // reset/clear 已释放
        }
        if (e.kind == EventKind::Send) {
            if (e.due_ms <= now_ms) {
                send_packet(dir, it->second, dest, generation);
            } else {
                schedule_send(dir, e.id, it->second, dest, e.due_ms - now_ms);
            }
        }
    }
    // 批内事件处理完才释放表项（dup 同 id 有两条事件）；字节由发送回调/timer 的 shared_ptr 保活。
    for (const auto& e : events) {
        pending_.erase(e.id);
    }
}

void Relay::send_packet(Direction dir, std::shared_ptr<const std::vector<std::uint8_t>> pkt,
    asio::ip::udp::endpoint dest, std::uint64_t generation)
{
    socket_.async_send_to(asio::buffer(*pkt), dest,
        [this, dir, pkt, generation](const asio::error_code& ec, std::size_t) {
            if (!ec && generations_[static_cast<std::size_t>(dir)] == generation) {
                engine_.note_tx(dir);
            }
        });
}

void Relay::schedule_send(Direction dir, std::uint64_t id,
    std::shared_ptr<const std::vector<std::uint8_t>> pkt,
    asio::ip::udp::endpoint dest, double delay_ms)
{
    const auto d = static_cast<std::size_t>(dir);
    const auto generation = generations_[d];
    auto timer = std::make_shared<asio::steady_timer>(io_);
    timer->expires_after(ms_to_duration(delay_ms));
    delayed_sends_[d].push_back({ id, timer });
    timer->async_wait([this, dir, id, pkt, dest, timer, generation](const asio::error_code& ec) {
        auto& delayed = delayed_sends_[static_cast<std::size_t>(dir)];
        const auto it = std::find_if(delayed.begin(), delayed.end(),
            [&timer](const DelayedSend& send) { return send.timer == timer; });
        if (it != delayed.end()) {
            delayed.erase(it);
        }
        // cancel() 与回调可能已同时排队；即使取消来迟，旧代次也绝不能发送或记 tx。
        if (!ec && generations_[static_cast<std::size_t>(dir)] == generation) {
            send_packet(dir, pkt, dest, generation);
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

void Relay::cancel_delayed(Direction dir)
{
    auto& delayed = delayed_sends_[static_cast<std::size_t>(dir)];
    for (auto& send : delayed) {
        send.timer->cancel();
    }
    delayed.clear();
}

void Relay::cancel_delayed(Direction dir, std::uint64_t id)
{
    auto& delayed = delayed_sends_[static_cast<std::size_t>(dir)];
    for (auto it = delayed.begin(); it != delayed.end();) {
        if (it->id == id) {
            it->timer->cancel();
            it = delayed.erase(it);
        } else {
            ++it;
        }
    }
}

void Relay::invalidate(Direction dir)
{
    const auto d = static_cast<std::size_t>(dir);
    ++generations_[d];
    cancel_delayed(dir);
    drain_timers_[d].cancel();
}

void Relay::discard(const std::vector<std::uint64_t>& ids)
{
    for (const auto id : ids) {
        pending_.erase(id);
        // 限速队列里的 id 不会已派发延迟事件；两个方向都检查，避免依赖 id 来源。
        cancel_delayed(Direction::Down, id);
        cancel_delayed(Direction::Up, id);
    }
}

void Relay::clear_pending()
{
    pending_.clear();
    invalidate(Direction::Down);
    invalidate(Direction::Up);
    client_learned_ = false;
    warned_no_client_ = false;
}

void Relay::clear_direction(Direction dir)
{
    invalidate(dir);
}

} // namespace aqua::impair