#include "impair_engine.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>

namespace aqua::impair {

namespace {

    double clamp_delay(double ms)
    {
        if (!std::isfinite(ms)) {
            return ms == std::numeric_limits<double>::infinity() ? kMaxDelayMs : 0.0;
        }
        return std::clamp(ms, 0.0, kMaxDelayMs);
    }

    double clamp_rate(double bps)
    {
        if (!std::isfinite(bps)) {
            return bps == std::numeric_limits<double>::infinity() ? kMaxRateBytesPerSec : kMinRateBytesPerSec;
        }
        return std::clamp(bps, kMinRateBytesPerSec, kMaxRateBytesPerSec);
    }

    double add_delay(double base, double extra)
    {
        return clamp_delay(base + extra);
    }

} // namespace

ImpairEngine::ImpairEngine(std::uint64_t seed)
    : seed_(seed)
{
    seed_stream(dirs_[0], Direction::Down);
    seed_stream(dirs_[1], Direction::Up);
}

void ImpairEngine::seed_stream(DirState& s, Direction dir)
{
    // seed_seq 只收 u32：把 u64 seed 拆两半，方向号做第三字，两方向流互不相关。
    std::seed_seq seq { static_cast<std::uint32_t>(seed_), static_cast<std::uint32_t>(seed_ >> 32),
        static_cast<std::uint32_t>(dir) };
    s.rng = std::mt19937_64(seq);
}

double ImpairEngine::uniform(DirState& s)
{
    return std::generate_canonical<double, 53>(s.rng);
}

bool ImpairEngine::burst_drop(DirState& s, double now_ms)
{
    const double p = s.cfg.burst_p;
    if (p <= 0.0) {
        return false;
    }
    if (p >= 1.0) {
        return true;
    }
    // 连续时间两态马尔可夫：bad 平均持续 mean_ms；good 平均持续 mean*(1-p)/p，
    // 使 bad 占空比 = p。按包间隔 dt 折算转移概率，包速率无关。
    const double dt = std::max(0.0, now_ms - s.ge_last_ms);
    s.ge_last_ms = now_ms;
    const double mean_bad = s.cfg.burst_mean_ms;
    const double mean_good = mean_bad * (1.0 - p) / p;
    const double u = uniform(s);
    if (s.ge_bad) {
        if (u < 1.0 - std::exp(-dt / mean_bad)) {
            s.ge_bad = false;
        }
    } else {
        if (u < 1.0 - std::exp(-dt / mean_good)) {
            s.ge_bad = true;
        }
    }
    if (!s.ge_bad) {
        return false;
    }
    return uniform(s) < p;
}

double ImpairEngine::current_delay_ms(Direction dir, double now_ms) const
{
    const auto& cfg = st(dir).cfg;
    if (!cfg.ramp) {
        return cfg.delay_base_ms;
    }
    const long double t_s = (static_cast<long double>(now_ms) - cfg.ramp_start_ms) / 1000.0L;
    if (t_s >= cfg.ramp_dur_s) {
        return cfg.ramp_to_ms;
    }
    const long double value = cfg.ramp_from_ms
        + (static_cast<long double>(cfg.ramp_to_ms) - cfg.ramp_from_ms) * (t_s / cfg.ramp_dur_s);
    return clamp_delay(static_cast<double>(value));
}

std::vector<Event> ImpairEngine::finish(Direction dir, std::uint64_t id, bool dup, double now_ms)
{
    auto& s = st(dir);
    double delay = current_delay_ms(dir, now_ms);
    if (s.cfg.delay_jitter_ms > 0.0) {
        delay = add_delay(delay, uniform(s) * s.cfg.delay_jitter_ms);
    }
    ++s.reorder_seq;
    if (s.cfg.reorder && s.cfg.reorder_every_nth > 0 && s.reorder_seq % s.cfg.reorder_every_nth == 0) {
        delay = add_delay(delay, s.cfg.reorder_hold_ms);
        ++s.cnt.reordered;
    }
    // 即便是直接调用 engine 的极大有限时间戳，也不能产生 inf 交给 chrono 转换。
    const double due = delay > std::numeric_limits<double>::max() - now_ms
        ? std::numeric_limits<double>::max()
        : now_ms + delay;
    if (due > now_ms) {
        ++s.cnt.delayed;
    }
    std::vector<Event> events;
    events.push_back({ id, EventKind::Send, due });
    if (dup) {
        events.push_back({ id, EventKind::Send, due });
    }
    return events;
}

void ImpairEngine::refill(DirState& s, double now_ms)
{
    const double cap = s.cfg.rate_bytes_per_sec; // 桶深 = 1s 量
    const double dt = std::max(0.0, now_ms - s.rate_last_ms);
    const long double refilled = static_cast<long double>(s.tokens)
        + static_cast<long double>(s.cfg.rate_bytes_per_sec) * dt / 1000.0L;
    s.tokens = static_cast<double>(std::min(static_cast<long double>(cap), refilled));
    s.rate_last_ms = now_ms;
}

std::vector<Event> ImpairEngine::drain_ready(Direction dir, double now_ms)
{
    auto& s = st(dir);
    std::vector<Event> events;
    while (!s.queue.empty() && s.tokens >= static_cast<double>(s.queue.front().size)) {
        const Queued q = s.queue.front();
        s.queue.pop_front();
        s.queue_bytes -= static_cast<double>(q.size);
        s.tokens -= static_cast<double>(q.size);
        auto sent = finish(dir, q.id, q.dup, now_ms);
        events.insert(events.end(), sent.begin(), sent.end());
    }
    return events;
}

std::vector<std::uint64_t> ImpairEngine::flush_queue(DirState& s)
{
    std::vector<std::uint64_t> ids;
    for (const auto& q : s.queue) {
        ids.push_back(q.id);
        ++s.cnt.drop_rate;
    }
    s.queue.clear();
    s.queue_bytes = 0.0;
    return ids;
}

std::vector<Event> ImpairEngine::process(Direction dir, std::uint64_t id, std::size_t size_bytes, double now_ms)
{
    auto& s = st(dir);
    ++s.cnt.rx;

    const bool dup = s.cfg.dup_p > 0.0 && uniform(s) < s.cfg.dup_p;
    if (dup) {
        ++s.cnt.dup;
    }

    const bool dropped = s.cfg.burst ? burst_drop(s, now_ms) : (s.cfg.loss_p > 0.0 && uniform(s) < s.cfg.loss_p);
    if (dropped) {
        ++s.cnt.drop_loss;
        return { { id, EventKind::DropLoss, now_ms } };
    }

    if (s.cfg.rate && s.cfg.rate_bytes_per_sec > 0.0) {
        refill(s, now_ms);
        auto events = drain_ready(dir, now_ms);
        s.queue.push_back({ id, size_bytes, dup });
        s.queue_bytes += static_cast<double>(size_bytes);
        const double cap = std::min(s.cfg.rate_bytes_per_sec,
            static_cast<double>(kMaxPendingBytesPerDirection));
        while ((s.queue_bytes > cap || s.queue.size() > kMaxPendingPacketsPerDirection) && !s.queue.empty()) {
            const Queued oldest = s.queue.front();
            s.queue.pop_front();
            s.queue_bytes -= static_cast<double>(oldest.size);
            ++s.cnt.drop_rate;
            events.push_back({ oldest.id, EventKind::DropRate, now_ms });
        }
        auto more = drain_ready(dir, now_ms);
        events.insert(events.end(), more.begin(), more.end());
        return events;
    }

    return finish(dir, id, dup, now_ms);
}

std::vector<Event> ImpairEngine::drain(Direction dir, double now_ms)
{
    auto& s = st(dir);
    if (!s.cfg.rate || s.cfg.rate_bytes_per_sec <= 0.0) {
        return { };
    }
    refill(s, now_ms);
    return drain_ready(dir, now_ms);
}

std::optional<double> ImpairEngine::next_drain_ms(Direction dir) const
{
    const auto& s = st(dir);
    if (s.queue.empty() || !s.cfg.rate || s.cfg.rate_bytes_per_sec <= 0.0) {
        return std::nullopt;
    }
    const double needed = std::max(0.0, static_cast<double>(s.queue.front().size) - s.tokens);
    const long double hint = static_cast<long double>(s.rate_last_ms)
        + static_cast<long double>(needed) / s.cfg.rate_bytes_per_sec * 1000.0L;
    if (!std::isfinite(hint) || hint > std::numeric_limits<double>::max()) {
        return std::numeric_limits<double>::max();
    }
    return static_cast<double>(hint);
}

void ImpairEngine::set_loss(Direction dir, double p)
{
    st(dir).cfg.loss_p = p;
}

void ImpairEngine::set_burst(Direction dir, double p, double mean_ms, double now_ms)
{
    auto& s = st(dir);
    s.cfg.burst = true;
    s.cfg.burst_p = p;
    s.cfg.burst_mean_ms = std::isfinite(mean_ms)
        ? std::max(std::numeric_limits<double>::min(), mean_ms)
        : kMaxDelayMs;
    s.ge_bad = false;
    s.ge_last_ms = now_ms;
}

void ImpairEngine::set_delay(Direction dir, double base_ms, double jitter_ms)
{
    auto& cfg = st(dir).cfg;
    cfg.delay_base_ms = clamp_delay(base_ms);
    cfg.delay_jitter_ms = clamp_delay(jitter_ms);
    cfg.ramp = false; // 显式新时延模型取代坡道
}

void ImpairEngine::set_ramp(Direction dir, double from_ms, double to_ms, double dur_s, double now_ms)
{
    auto& cfg = st(dir).cfg;
    cfg.ramp = true;
    cfg.ramp_from_ms = clamp_delay(from_ms);
    cfg.ramp_to_ms = clamp_delay(to_ms);
    cfg.ramp_dur_s = std::isfinite(dur_s)
        ? std::clamp(dur_s, 0.001, kMaxRampDurationS)
        : kMaxRampDurationS;
    cfg.ramp_start_ms = now_ms;
}

void ImpairEngine::set_reorder(Direction dir, std::uint64_t every_nth, double hold_ms)
{
    auto& cfg = st(dir).cfg;
    cfg.reorder = true;
    cfg.reorder_every_nth = every_nth;
    cfg.reorder_hold_ms = clamp_delay(hold_ms);
}

void ImpairEngine::set_dup(Direction dir, double p)
{
    st(dir).cfg.dup_p = p;
}

std::vector<std::uint64_t> ImpairEngine::set_rate(Direction dir, double bytes_per_sec, double now_ms)
{
    auto& s = st(dir);
    auto discarded = flush_queue(s);
    s.cfg.rate = true;
    s.cfg.rate_bytes_per_sec = clamp_rate(bytes_per_sec);
    s.tokens = s.cfg.rate_bytes_per_sec;
    s.rate_last_ms = now_ms;
    return discarded;
}

std::vector<std::uint64_t> ImpairEngine::clear(Direction dir)
{
    auto& s = st(dir);
    auto discarded = flush_queue(s);
    s.cfg = DirectionConfig { };
    s.ge_bad = false;
    s.ge_last_ms = 0.0;
    s.reorder_seq = 0;
    s.tokens = 0.0;
    s.rate_last_ms = 0.0;
    return discarded;
}

std::vector<std::uint64_t> ImpairEngine::reset()
{
    auto discarded = clear(Direction::Down);
    auto up_ids = clear(Direction::Up);
    discarded.insert(discarded.end(), up_ids.begin(), up_ids.end());
    for (std::size_t i = 0; i < dirs_.size(); ++i) {
        dirs_[i].cnt = Counters { };
        seed_stream(dirs_[i], static_cast<Direction>(i));
    }
    return discarded;
}

void ImpairEngine::note_tx(Direction dir, std::uint64_t n)
{
    st(dir).cnt.tx += n;
}

void ImpairEngine::note_delay_overflow(Direction dir)
{
    ++st(dir).cnt.drop_rate;
}

Counters ImpairEngine::counters(Direction dir) const
{
    return st(dir).cnt;
}

const DirectionConfig& ImpairEngine::config(Direction dir) const
{
    return st(dir).cfg;
}

bool ImpairEngine::burst_bad(Direction dir) const
{
    return st(dir).ge_bad;
}

std::string ImpairEngine::stats_json(Direction dir, double now_ms) const
{
    const auto& c = st(dir).cnt;
    return std::format(
        R"({{"dir":"{}","rx":{},"tx":{},"drop_loss":{},"drop_rate":{},"dup":{},"delayed":{},"reordered":{},"delay_cur_ms":{:.3f}}})",
        direction_name(dir), c.rx, c.tx, c.drop_loss, c.drop_rate, c.dup, c.delayed, c.reordered,
        current_delay_ms(dir, now_ms));
}

} // namespace aqua::impair