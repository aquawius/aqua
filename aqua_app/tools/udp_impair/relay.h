#ifndef AQUA_APP_TOOLS_UDP_IMPAIR_RELAY_H
#define AQUA_APP_TOOLS_UDP_IMPAIR_RELAY_H

#include "impair_engine.h"

#include <asio.hpp>

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <vector>

namespace aqua::impair {

// 单 socket UDP 转发：up = client->upstream，down = upstream->client。
// client endpoint 从第一个上行包学习（单 client 假设）；reset 后重新学习。
// 所有状态只在 io_context 线程上触碰（control 命令也在同一 io 上执行）。
class Relay {
public:
    Relay(asio::io_context& io, ImpairEngine& engine, const Clock& clock,
        asio::ip::udp::endpoint upstream, std::uint16_t listen_port);

    std::uint16_t listen_port() const;

    void discard(const std::vector<std::uint64_t>& ids);
    void clear_pending();
    void clear_direction(Direction dir);

private:
    struct DelayedSend {
        std::uint64_t id;
        std::shared_ptr<asio::steady_timer> timer;
    };

    void cancel_delayed(Direction dir);
    void cancel_delayed(Direction dir, std::uint64_t id);
    void invalidate(Direction dir);
    void start_receive();
    void on_receive(const asio::error_code& ec, std::size_t n);
    void handle_events(Direction dir, const std::vector<Event>& events, double now_ms);
    void send_packet(Direction dir, std::shared_ptr<const std::vector<std::uint8_t>> pkt,
        asio::ip::udp::endpoint dest, std::uint64_t generation);
    void schedule_send(Direction dir, std::uint64_t id,
        std::shared_ptr<const std::vector<std::uint8_t>> pkt,
        asio::ip::udp::endpoint dest, double delay_ms);
    void arm_drain(Direction dir, double now_ms);

    asio::io_context& io_;
    ImpairEngine& engine_;
    const Clock& clock_;
    asio::ip::udp::endpoint upstream_;
    asio::ip::udp::socket socket_;
    asio::ip::udp::endpoint sender_;
    asio::ip::udp::endpoint client_;
    bool client_learned_ = false;
    bool warned_no_client_ = false;
    std::array<std::uint8_t, 65536> rx_buf_;
    std::map<std::uint64_t, std::shared_ptr<const std::vector<std::uint8_t>>> pending_;
    std::uint64_t next_id_ = 1;
    std::array<asio::steady_timer, 2> drain_timers_;
    // 延迟发送 timer 必须可取消；generation 同时阻止取消前已排队的回调影响新代次。
    std::array<std::vector<DelayedSend>, 2> delayed_sends_;
    std::array<std::uint64_t, 2> generations_ { 0, 0 };
};

} // namespace aqua::impair

#endif