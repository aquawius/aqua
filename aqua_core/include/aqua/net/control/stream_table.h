#ifndef AQUA_NET_CONTROL_STREAM_TABLE_H
#define AQUA_NET_CONTROL_STREAM_TABLE_H

// 按客户端编码的**流表**。
//
// 模型：一条"流"= 一个 codec 配置 + 一个编码器 + 一个 SSRC + 一套序号。客户端在握手时
// 请求配置；配置完全相同就**复用同一条流**（一个编码器、一份 datagram，扇出给多个订阅者），
// 不同配置各建一条。
//
// 这个文件只管"有哪些流、谁订阅了谁、还够不够开新流"，不做编码、不做 IO、不碰会话状态：
//   - 键的合法性与"能否表达成帧数"由 validate_stream_key() 判定（纯函数）；
//   - 分配/复用/释放由 StreamTable 维护（引用计数，最后一个订阅者离开即释放 id）；
//   - 上限（max_streams）是产品约束：客户端数量少，流数量必须跟着有界。
//
// 线程契约：
//   - 写侧（join / leave）只在控制线程（会话建立/断开）上调用；它们自己取 mutex_。
//   - 发送 worker 不直接遍历表：先读 generation()（原子），变了才 snapshot() 拿一份
//     一致性拷贝，之后不再加锁。
//   - find() / find_by_key() / size() 内部加锁，可从任意线程调用（诊断、测试）。
//   构造函数完成后 capabilities() 不可变，返回引用且无需加锁。

#include "aqua/audio/audio_format.h"
#include "aqua/config/audio_config.h"
#include "aqua/config/network_config.h"
#include "aqua/config/control_config.h"
#include "aqua/audio/codec/media_codec.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace aqua::net {

// 流的身份：这些字段全相同才共享一条流。packet_ms 精确到 1e-6 ms（档位是 2/2.5/5 这种），
// 用整数微秒避免浮点相等比较带来的"看起来一样却不共享"。
struct StreamKey {
    audio::MediaCodecKind codec = audio::MediaCodecKind::Pcm;
    std::uint32_t sample_rate = config::DEFAULT_AUDIO_SAMPLE_RATE;
    std::uint32_t channels = config::DEFAULT_AUDIO_CHANNELS;
    audio::AudioEncoding encoding = config::DEFAULT_AUDIO_ENCODING;
    std::uint32_t packet_us
        = static_cast<std::uint32_t>(config::DEFAULT_PCM_PACKET_MS * 1000.0); // 打包时长（微秒）
    std::uint32_t opus_bitrate_kbps = 0; // 仅 Opus 有意义

    [[nodiscard]] bool operator==(const StreamKey&) const = default;
};

// 握手可用的服务端能力。全部来自 ServerRuntimeConfig / StreamProfile 的既有约束，
// 不在这里另造一套数字。
struct ServerCapabilities {
    std::uint32_t max_streams = config::DEFAULT_MAX_STREAMS; // 不同配置的流上限（客户端上限之外的硬约束）
    std::uint32_t max_frame_bytes = config::UDP_AUDIO_MAX_FRAME_BYTES;
    std::uint32_t min_frame_count = config::MIN_FRAMES_PER_SLOT;
    std::uint32_t max_datagram_bytes = config::UDP_AUDIO_PAYLOAD_BYTES;
    bool allow_pcm = config::DEFAULT_ALLOW_PCM_CONNECTION;
    bool allow_opus = config::DEFAULT_ALLOW_OPUS_CONNECTION;
    // 每条流自己的默认打包时长（微秒）。客户端只指定 codec、不指定 packet_us 时，
    // 协商用这里的值补齐（与会话 codec 相同时仍沿用会话的实际时长——会话才是
    // 服务端自己的流，也可能被显式 F 覆盖）。二者来自 ServerRuntimeConfig 的
    // per-codec 默认值，不是第二套产品数字。
    std::uint32_t default_pcm_packet_us
        = static_cast<std::uint32_t>(config::DEFAULT_PCM_PACKET_MS * 1000.0);
    std::uint32_t default_opus_packet_us
        = static_cast<std::uint32_t>(config::DEFAULT_OPUS_PACKET_MS * 1000.0);
    // 客户端请求 Opus 但不指定码率时，协商层补的服务端默认值。它是能力的一部分：
    // 客户端据此知道"0 会变成什么"，而不是只能从握手结果反推。
    std::uint32_t default_opus_bitrate_kbps = config::DEFAULT_OPUS_BITRATE_KBPS;
    // 是否支持**每条流自己的打包时长**。为 false 时第二条流必须与会话同帧几何
    // （帧队列只能供一种帧长）；为 true 时由块环按流切帧。
    bool per_stream_packet_duration = false;
    // Opus 的硬约束：48 kHz、1–2 声道、合法帧长、码率范围。
    std::uint32_t opus_rate = config::DEFAULT_AUDIO_SAMPLE_RATE;
    std::uint32_t opus_max_channels = config::DEFAULT_AUDIO_CHANNELS;
    std::uint32_t opus_min_kbps = config::OPUS_MIN_BITRATE_KBPS;
    std::uint32_t opus_max_kbps = config::OPUS_MAX_BITRATE_KBPS;

    // 该 codec 的默认打包时长（微秒）。**未知 codec 返回 0**，不能回落到 PCM：
    // 协商层先拒绝未知 codec；这里若把未知值当 PCM，会让"codec 填错"看起来像
    // 一条合法的 PCM 默认流。
    [[nodiscard]] constexpr std::uint32_t default_packet_us(
        audio::MediaCodecKind codec) const noexcept
    {
        switch (codec) {
        case audio::MediaCodecKind::Pcm:
            return default_pcm_packet_us;
        case audio::MediaCodecKind::Opus:
            return default_opus_packet_us;
        }
        return 0;
    }
};

// 拒绝原因：结构化，GUI 直接显示；detail 是给人看的一句话。
enum class StreamReject : std::uint8_t {
    None = 0,
    CodecUnsupported,
    RateUnsupported,
    ChannelsUnsupported,
    PacketDurationUnsupported,
    BitrateUnsupported,
    FrameTooLarge,
    StreamLimitReached,
};

[[nodiscard]] constexpr const char* stream_reject_name(StreamReject reason) noexcept
{
    switch (reason) {
    case StreamReject::None:
        return "none";
    case StreamReject::CodecUnsupported:
        return "codec_unsupported";
    case StreamReject::RateUnsupported:
        return "rate_unsupported";
    case StreamReject::ChannelsUnsupported:
        return "channels_unsupported";
    case StreamReject::PacketDurationUnsupported:
        return "packet_duration_unsupported";
    case StreamReject::BitrateUnsupported:
        return "bitrate_unsupported";
    case StreamReject::FrameTooLarge:
        return "frame_too_large";
    case StreamReject::StreamLimitReached:
        return "stream_limit_reached";
    }
    return "unknown";
}

struct KeyValidation {
    StreamReject reject = StreamReject::None;
    std::uint32_t packet_frames = 0; // 派生的帧数（reject 非 None 时无意义）
    // 由 packet_frames 反推的实际打包时长（微秒）。采样率不能整除时它与请求值不同
    // （例如 44.1 kHz 请求 2 ms → 88 帧 → 1995 µs），**这个才是对外的真值**。
    std::uint32_t actual_packet_us = 0;
    std::string detail; // 人类可读，给 GUI/日志

    [[nodiscard]] bool ok() const noexcept { return reject == StreamReject::None; }
};

// 纯函数：能力 + 键 → 能否表达成一条流（帧数、格式约束、PCM 产品包时长上下界、
// Opus 帧长白名单）。包时长边界统一在这里校验，调用方不再另判协商请求。
[[nodiscard]] KeyValidation validate_stream_key(
    const ServerCapabilities& caps, const StreamKey& key);

struct StreamEntry {
    std::uint32_t stream_id = 0;
    std::uint32_t ssrc = 0;
    StreamKey key { };
    std::uint32_t packet_frames = 0;
    std::uint32_t subscribers = 0;
};

// 分配/复用/释放。id 从 1 起（0 = 无效，与 session id 的习惯一致）。
class StreamTable final {
public:
    explicit StreamTable(const ServerCapabilities& caps, std::uint32_t ssrc_seed = 0x5A17u);

    // 加入一条流：键相同就复用（subscribers +1），否则分配新 id。
    // 达到 max_streams 且无法复用时返回 StreamReject::StreamLimitReached。
    struct JoinResult {
        StreamReject reject = StreamReject::None;
        StreamEntry entry { };
        bool reused = false; // true = 复用了已有流（同配置共享）
        std::string detail; // reject 非 None 时为人类可读原因
    };
    [[nodiscard]] JoinResult join(const StreamKey& key);

    // 离开：subscribers -1；归零即从表中移除，id 不复用。
    // id 从 1 起单调分配；同配置复用仅发生在条目仍存在时。
    // 返回 false 表示该 id 不存在（重复离开/未知 id）。
    bool leave(std::uint32_t stream_id);

    // 以下三个读取都**自己加锁**（可从任意线程调用）；不要在一次外部调用里假设
    // "读到的两个值属于同一时刻"，需要一致性就取 snapshot()。
    [[nodiscard]] std::optional<StreamEntry> find(std::uint32_t stream_id) const;
    [[nodiscard]] std::optional<StreamEntry> find_by_key(const StreamKey& key) const;
    [[nodiscard]] std::size_t size() const;
    // **不要用 entries()**：它返回内部 vector 的引用，而发送 worker 线程每帧都要遍历它，
    // 控制线程此时可能在 join() 里 push_back（vector 重分配 ⇒ 悬空引用/迭代器）。
    // 读路径改成两步：先读 generation()（原子、无锁），变了才 snapshot() 拿一份拷贝。
    [[nodiscard]] std::uint64_t generation() const noexcept
    {
        return generation_.load(std::memory_order_acquire);
    }
    // 一致性快照：加锁拷贝一份。只在 generation 变化时调用（拓扑变更，不是每帧）。
    [[nodiscard]] std::vector<StreamEntry> snapshot() const
    {
        const std::lock_guard lock(mutex_);
        return entries_;
    }
    [[nodiscard]] const ServerCapabilities& capabilities() const noexcept { return caps_; }

private:
    // 调用方必须已持 mutex_（join 的查重路径）。
    [[nodiscard]] std::optional<StreamEntry> find_by_key_locked(const StreamKey& key) const;

    ServerCapabilities caps_;
    std::vector<StreamEntry> entries_;
    // 保护 entries_：写侧是控制线程，读侧是发送 worker（只看快照 + 原子 generation）。
    mutable std::mutex mutex_;
    std::atomic<std::uint64_t> generation_ { 0 };
    std::uint32_t next_stream_id_ = 1;
    std::uint32_t next_ssrc_ = 0;
};

// 客户端的握手请求：先要 desired，再按顺序退让到 acceptable（GUI 可以给次选）。
struct StreamRequest {
    StreamKey desired { };
    std::vector<StreamKey> acceptable;
    std::uint32_t max_datagram_bytes = config::UDP_AUDIO_PAYLOAD_BYTES;
};

struct NegotiationOutcome {
    StreamReject reject = StreamReject::None;
    StreamEntry entry { }; // reject == None 时有效
    bool reused = false; // 命中了已有流（同配置共享）
    // 命中的是第几个候选：0 = desired，i >= 1 = acceptable[i-1]。
    std::size_t chosen = 0;
    std::string detail; // 人话，GUI 直接显示
    // 服务端实际能提供什么（拒绝时用来让用户改，而不是只丢一句"失败"）。
    std::vector<std::string> server_can;

    [[nodiscard]] bool ok() const noexcept { return reject == StreamReject::None; }
};

// 裁决：按 desired → acceptable 顺序找第一个合法且能加入的候选。
// 全部失败时，reject 取 **desired** 的原因（用户最先表达的那个），并填好 server_can。
[[nodiscard]] NegotiationOutcome negotiate(StreamTable& table, const StreamRequest& request);

} // namespace aqua::net

#endif // AQUA_NET_CONTROL_STREAM_TABLE_H
