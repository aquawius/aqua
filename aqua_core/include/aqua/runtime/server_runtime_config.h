#ifndef AQUA_RUNTIME_SERVER_RUNTIME_CONFIG_H
#define AQUA_RUNTIME_SERVER_RUNTIME_CONFIG_H

#include "aqua/audio/audio_format.h"
#include "aqua/audio/capture/audio_capture_config.h"
#include "aqua/audio/codec/media_codec.h"
#include "aqua/config/audio_config.h"
#include "aqua/config/control_config.h"
#include "aqua/config/network_config.h"
#include "aqua/config/runtime_config.h"
#include "aqua/net/control/stream_table.h"
#include "aqua/net/udp/packet_duration.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace aqua::runtime {

// 音频格式在构造时一次性解析（config.format 优先，否则用后端默认格式），
// 会话内不可变（Format immutable）。采集设备运行期可切换：设备故障/默认
// 设备变化由 CaptureManager 按候选链重建采集端点（doc/devices_and_switching.md §5.3），
// 会话格式、packetizer 与时间线不受影响。
struct ServerRuntimeConfig {
    // nullopt = use capture backend shared-mode default format.
    // ServerRuntime 的唯一格式入口；capture.format 必须保持 nullopt，重复配置明确拒绝。
    std::optional<audio::AudioFormat> format;
    // 显式会话 F（`--audio-packet-frames`，开发/AB 用）：非 0 时**覆盖**会话默认
    // 打包时长，是会话几何的唯一来源。0 = 由 default_codec 对应默认时长派生。
    std::uint32_t packet_frames = 0;
    // 各 codec 的默认打包时长（毫秒）。会话本身的默认时长取
    // default_codec 那一项；客户端只指定 codec 而不指定时长时，按它请求的
    // codec 取对应项（per-stream 协商）。合法区间 (0, 100] ms，Opus 还必须在
    // 产品菜单 2.5/5/10/20 ms 内。校验在 CLI 与 start() 各有一道（Core 是公共入口）。
    double default_pcm_packet_duration_ms = config::DEFAULT_PCM_PACKET_MS;
    double default_opus_packet_duration_ms = config::DEFAULT_OPUS_PACKET_MS;
    // 未指定 Opus 码率的客户端（以及服务端自己的 Opus 流）使用的默认码率。
    // 客户端显式请求时以请求值为准，这里只决定"没表态"时的下发值。
    std::uint32_t default_opus_bitrate_kbps = config::DEFAULT_OPUS_BITRATE_KBPS;
    // 逐族绑定地址：**控制面 TCP 与数据面 UDP 共用**。空字符串 = 关闭该族
    // （两条面一起关，CLI 的 `none`）。IPv6 可带 zone id。
    std::string ipv4 = config::DEFAULT_UDP_IPV4;
    std::string ipv6 = config::DEFAULT_UDP_IPV6;
    // 控制面端口（TCP；数据面恒走 UDP，同一数字端口互不冲突）。
    std::uint16_t tcp_port = config::DEFAULT_TCP_PORT;
    // 会话/主 codec（`--default-codec`）：服务端自己的流、未表态客户端的默认，
    // 并决定会话格式（Opus 会话固定 48 kHz）与会话默认打包时长。一次运行一个值。
    audio::MediaCodecKind default_codec { audio::MediaCodecKind::Pcm };
    // 是否允许客户端按流协商 PCM / Opus（`--allow-pcm-connection` /
    // `--allow-opus-connection`）。直接灌进 ServerCapabilities.allow_pcm/opus；
    // 至少开一个，且 default_codec 必须在允许集合内。
    bool allow_pcm_connection = config::DEFAULT_ALLOW_PCM_CONNECTION;
    bool allow_opus_connection = config::DEFAULT_ALLOW_OPUS_CONNECTION;
    // 两族共用的数据面端口。必须 > 0：临时端口一旦被握手通告出去就是错的
    // （本层校验，不依赖 CLI 是否拦过）。
    std::uint16_t udp_port = config::DEFAULT_UDP_PORT;
    std::chrono::milliseconds session_timeout { aqua::config::SESSION_TIMEOUT };
    std::chrono::milliseconds session_reap_interval { aqua::config::SESSION_REAP_INTERVAL };
    audio::AudioCaptureConfig capture {
        .source = audio::AudioCaptureSource::OUTPUT_LOOPBACK,
        .route = audio::AudioRoute::follow_system(),
        .format = std::nullopt,
        .frames_per_buffer = config::DEFAULT_AUDIO_FRAMES_PER_BUFFER,
    };

    // 该 codec 的默认打包时长（毫秒）。只读配置，不做 codec 合法性判断。
    [[nodiscard]] double default_packet_duration_ms(audio::MediaCodecKind codec) const noexcept
    {
        return codec == audio::MediaCodecKind::Opus ? default_opus_packet_duration_ms
                                                    : default_pcm_packet_duration_ms;
    }

    // 会话实际使用的打包时长请求（毫秒）：显式 F 存在时为 0（F 赢），否则取
    // default_codec 的默认值。非法值返回 0，交由 start() 的显式校验拒绝；
    // 这样构造期不会把 NaN/inf 喂进帧几何算式。
    [[nodiscard]] double session_packet_duration_ms() const noexcept
    {
        if (packet_frames != 0 || !net::is_valid_packet_duration_ms(
                default_packet_duration_ms(default_codec))) {
            return 0.0;
        }
        return default_packet_duration_ms(default_codec);
    }
};

// 由配置生成握手能力（纯函数）：allow_pcm/opus 直接取配置，per-codec 默认
// 打包时长按毫秒→微秒换算。start() 用同一函数，测试可不动设备直接钉住契约。
[[nodiscard]] net::ServerCapabilities make_server_capabilities(
    const ServerRuntimeConfig& config) noexcept;

// 每个被允许的 codec 都有一条"客户端只表态 codec、不表态时长"时使用的默认流。
// 这条流必须能在**当前会话几何**下表达（帧数/帧字节/包时长下限），否则不能把
// allow_xxx 广告出去。判定顺序固定为：先主 codec（config.default_codec），再次级
// codec；主 codec 失败 = start() 必须拒绝；次级失败 = 关闭该 codec 的 allow 位
// 并在启动日志里告警（例：44.1 kHz 会话无法提供 Opus，因为 Opus 固定 48 kHz）。
// start() 与测试共用这一个函数，避免"广告能力"和"校验默认流"各写一套。
struct DefaultStreamCapabilities {
    net::ServerCapabilities caps;
    // 非 None 表示主 codec 的默认流不可表达：start() 必须以该原因拒绝启动。
    net::StreamReject reject = net::StreamReject::None;
    std::string detail;
    // 默认流不可表达、因而已被关闭的次级 codec（caps.allow_* 同步置 false）。
    std::vector<audio::MediaCodecKind> disabled_codecs;
    // 第一个被关闭 codec 的原因（人类可读，含 codec/时长/几何）。
    std::string disabled_detail;
};

[[nodiscard]] DefaultStreamCapabilities validate_default_stream_capabilities(
    const ServerRuntimeConfig& config, const audio::AudioFormat& session_format);

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_SERVER_RUNTIME_CONFIG_H
