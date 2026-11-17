#ifndef AQUA_APP_TOOLS_UDP_IMPAIR_IMPAIR_ENGINE_H
#define AQUA_APP_TOOLS_UDP_IMPAIR_IMPAIR_ENGINE_H

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace aqua::impair {

enum class Direction : std::size_t { Down = 0, Up = 1 };

inline const char* direction_name(Direction dir)
{
    return dir == Direction::Down ? "down" : "up";
}

struct Clock {
    std::chrono::steady_clock::time_point epoch = std::chrono::steady_clock::now();

    double now_ms() const
    {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - epoch).count();
    }
};

struct DirectionConfig {
    double loss_p = 0.0;

    bool burst = false;
    double burst_p = 0.0;
    double burst_mean_ms = 0.0;

    double delay_base_ms = 0.0;
    double delay_jitter_ms = 0.0;

    bool ramp = false;
    double ramp_from_ms = 0.0;
    double ramp_to_ms = 0.0;
    double ramp_dur_s = 0.0;
    double ramp_start_ms = 0.0;

    bool reorder = false;
    std::uint64_t reorder_every_nth = 0;
    double reorder_hold_ms = 0.0;

    double dup_p = 0.0;

    bool rate = false;
    double rate_bytes_per_sec = 0.0;
};

struct Counters {
    std::uint64_t rx = 0;
    std::uint64_t tx = 0;
    std::uint64_t drop_loss = 0;
    std::uint64_t drop_rate = 0;
    std::uint64_t dup = 0;
    std::uint64_t delayed = 0;
    std::uint64_t reordered = 0;
};

enum class EventKind : std::uint8_t { Send, DropLoss, DropRate };

struct Event {
    std::uint64_t id = 0;
    EventKind kind = EventKind::Send;
    double due_ms = 0.0;
};

// 纯逻辑损伤模型：不碰 IO，时间由调用方以 ms 传入（relay 用 steady_clock，单测用虚拟时间）。
// 组合顺序 dup -> loss/burst -> rate -> delay/reorder；每方向独立 PRNG 流（seed_seq{seed, dir}）。
class ImpairEngine {
public:
    explicit ImpairEngine(std::uint64_t seed);

    // 返回本包事件（限速模式会附带放出此前扣住的排队包事件）。无 Send 事件的 id
    // 或被丢、或被限速队列扣住（字节所有权仍在调用方，等 drain() 放出或溢出 DropRate）。
    std::vector<Event> process(Direction dir, std::uint64_t id, std::size_t size_bytes, double now_ms);
    std::vector<Event> drain(Direction dir, double now_ms);
    std::optional<double> next_drain_ms(Direction dir) const;

    void set_loss(Direction dir, double p);
    void set_burst(Direction dir, double p, double mean_ms, double now_ms);
    void set_delay(Direction dir, double base_ms, double jitter_ms);
    void set_ramp(Direction dir, double from_ms, double to_ms, double dur_s, double now_ms);
    void set_reorder(Direction dir, std::uint64_t every_nth, double hold_ms);
    void set_dup(Direction dir, double p);
    // 改速率/清方向会丢弃限速队列里扣住的包，返回其 id 让 relay 释放字节。
    std::vector<std::uint64_t> set_rate(Direction dir, double bytes_per_sec, double now_ms);
    std::vector<std::uint64_t> clear(Direction dir);
    std::vector<std::uint64_t> reset();

    void note_tx(Direction dir, std::uint64_t n = 1);
    Counters counters(Direction dir) const;
    const DirectionConfig& config(Direction dir) const;
    double current_delay_ms(Direction dir, double now_ms) const;
    std::string stats_json(Direction dir, double now_ms) const;

    bool burst_bad(Direction dir) const;

private:
    struct Queued {
        std::uint64_t id;
        std::size_t size;
        bool dup;
    };

    struct DirState {
        DirectionConfig cfg;
        Counters cnt;
        std::mt19937_64 rng;
        bool ge_bad = false;
        double ge_last_ms = 0.0;
        std::uint64_t reorder_seq = 0;
        double tokens = 0.0;
        double rate_last_ms = 0.0;
        std::deque<Queued> queue;
        double queue_bytes = 0.0;
    };

    DirState& st(Direction dir) { return dirs_[static_cast<std::size_t>(dir)]; }
    const DirState& st(Direction dir) const { return dirs_[static_cast<std::size_t>(dir)]; }

    double uniform(DirState& s);
    bool burst_drop(DirState& s, double now_ms);
    std::vector<Event> finish(Direction dir, std::uint64_t id, bool dup, double now_ms);
    void refill(DirState& s, double now_ms);
    std::vector<Event> drain_ready(Direction dir, double now_ms);
    std::vector<std::uint64_t> flush_queue(DirState& s);
    void seed_stream(DirState& s, Direction dir);

    std::uint64_t seed_;
    std::array<DirState, 2> dirs_;
};

} // namespace aqua::impair

#endif