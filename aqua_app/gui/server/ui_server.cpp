#include "ui_server.h"

#include "app_style.h"
#include "log_buffer.h"
#include "server_settings.h"
#include "ui_format.h"
#include "ui_layout.h"
#include "ui_strings.h"

#include <aqua/audio/audio_error.h>
#include <aqua/audio/audio_format.h>
#include <aqua/audio/capture/capture_state.h>
#include <aqua/audio/devices/audio_device_manager.h>
#include <aqua/audio/devices/audio_route.h>
#include <aqua/audio/devices/route_policy.h>
#include <aqua/logger/logger.h>
#include <aqua/net/address/address_utils.h>
#include <aqua/net/address/ip_family.h>
#include <aqua/runtime/runtime_state.h>

#include <aqua_app/cli/cli_version.h>

#include <asio.hpp>
#include <imgui.h>

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// 服务端 GUI 的编排层。
//
// 版式（2026-11-06 第三轮，与 client 同构）：
//   菜单栏（文件 / 设置 / 帮助）
//   └ 主窗口
//     ├ tab：服务 | 运行日志
//     │   ├ 服务：参数卡片（地址 / 端口 / 逐族勾选 / 采集设备 / 大按钮）
//     │   │        + 运行信息卡（音频格式一行 + 四行采集读数，一列对齐）
//     │   │        + 会话卡（吃满剩余高度，表内滚动）
//     │   └ 日志页：与 client 完全相同的日志面板
//     └ 状态栏（● 阶段 / 控制端点 / 数据面实际绑定 ……………… 运行时长）
//
// 统计与高级设置都在「设置」模态里（外观 / 统计 / 高级），与 client 的三个 tab
// 一一对应：主页面只留"一眼要看到的东西"，明细不占常驻版面。
//
// 三个刻意的取舍：
//   1. 音频格式占**一行**（与 client 遥测面板的第一行同形：灰标签 + 等宽格式串）：
//      它是"这一次运行在传什么"，一次运行内不变，占一整张表不值得。采集的四行
//      读数与它共用同一个值列（kValueX），竖着看是一条线。
//   2. 主页面不铺表格线（统计页才铺）：运行信息用"标签列 + 行距"分隔，会话卡只
//      画内部分隔线，外框唯一。两张框套在一起时那道 8px 的缝会显得像没对齐。
//   3. 所有"启动后才有"的读数都用「-」占位，几何不随阶段跳动。

namespace aqua::gui {
namespace {

struct EncodingChoice {
    aqua::audio::AudioEncoding encoding;
    const char* name;
};

// 顺序即下拉框顺序；默认下标 2 = PCM F32LE（core 的默认编码）。
constexpr EncodingChoice kEncodings[] = {
    { aqua::audio::AudioEncoding::PCM_S16LE, "PCM S16LE" },
    { aqua::audio::AudioEncoding::PCM_S32LE, "PCM S32LE" },
    { aqua::audio::AudioEncoding::PCM_F32LE, "PCM F32LE" },
    { aqua::audio::AudioEncoding::PCM_S24LE, "PCM S24LE" },
    { aqua::audio::AudioEncoding::PCM_U8, "PCM U8" },
};
constexpr int kEncodingCount = static_cast<int>(sizeof(kEncodings) / sizeof(kEncodings[0]));

// Opus 的产品档位（与 core 的 is_product_opus_packet_duration_ms 同一条菜单）。
// GUI 用下拉框而不是自由输入：菜单外的值在核心里本来就会被拒绝。
constexpr double kOpusPacketMsMenu[] = { 2.5, 5.0, 10.0, 20.0 };
constexpr int kOpusPacketMsCount
    = static_cast<int>(sizeof(kOpusPacketMsMenu) / sizeof(kOpusPacketMsMenu[0]));
// 与 Android 客户端同一组 Opus 码率档位；服务端默认值不能是"自动"，必须给客户端
// 一个确定的码率。
constexpr std::uint32_t kOpusBitrateMenu[] = { 32, 64, 80, 96, 128, 160, 192, 256, 320 };
constexpr int kOpusBitrateCount
    = static_cast<int>(sizeof(kOpusBitrateMenu) / sizeof(kOpusBitrateMenu[0]));

constexpr const char* kCaptureSources[] = { "系统输出（loopback）", "输入设备（麦克风）" };
constexpr int kCaptureSourceCount = 2;

constexpr const char* kCodecNames[] = { "PCM（无损，码率由格式决定）", "Opus（有损，码率可调）" };
constexpr int kCodecCount = 2;

constexpr const char* kSettingsTitle = "设置";

// 占位符：所有"启动后才有"的读数都用它（就是一个短横线），几何不随阶段跳动。
// 不要用整句话代替占位——那会让"这里本来该有个数"变成一段说明文字。
constexpr const char* kDash = "-";

// 运行信息卡的"标签列"宽度：音频格式行与下面四行读数共用同一个值列，
// 竖着看过去值是一条线（这是这张卡唯一的对齐轴，改宽度只会让两边一起动）。
// 96px = 最宽的标签「合成 / 事件」+ 20px 呼吸位。
constexpr float kValueX = 96.0f;

// 设备下拉第一项：跟随系统默认（与 client 的「系统默认（跟随）」同名）。
constexpr const char* kFollowSystemLabel = "系统默认（跟随）";

std::string fmt_text(const char* fmt, ...)
{
    // 1024：统计页个别行会拼多段计数（采集事件 + 时间线 + 端点），512 可能截尾。
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    return buf;
}

int encoding_index_of(aqua::audio::AudioEncoding encoding)
{
    for (int i = 0; i < kEncodingCount; ++i) {
        if (kEncodings[i].encoding == encoding) {
            return i;
        }
    }
    return 2; // 未知编码按默认显示
}

const char* encoding_name_of(aqua::audio::AudioEncoding encoding)
{
    return kEncodings[encoding_index_of(encoding)].name;
}

const char* codec_text(aqua::audio::MediaCodecKind codec)
{
    return codec == aqua::audio::MediaCodecKind::Opus ? "Opus" : "PCM";
}

// 会话行的流格式完全取 StreamEntry 快照。packet_ms 已由实际 F / 采样率回算，
// 44.1 kHz 等不能整除的会话因此显示真实时长，而不是请求时的标称 ms。
std::string session_stream_summary(const SessionRow& row)
{
    if (!row.stream_known) {
        return kDash;
    }
    std::string value = std::string(codec_text(row.codec)) + " / "
        + format_sample_rate(static_cast<int>(row.sample_rate)) + " / "
        + format_channels(static_cast<int>(row.channels)) + " / "
        + encoding_name_of(row.encoding);
    if (row.packet_ms > 0.0) {
        value += " / " + format_ms(row.packet_ms);
    }
    if (row.codec == aqua::audio::MediaCodecKind::Opus
        && row.opus_bitrate_kbps != 0) {
        value += fmt_text(" / %u kbps", row.opus_bitrate_kbps);
    }
    return value;
}

// 采集统计里的帧数属于设备格式（capture_format），不是会话格式（audio_format）。
// Opus 会话固定 48 kHz，但设备可能是 44.1 kHz；混用会让所有采集毫秒读数偏 8.8%。
std::uint32_t capture_rate_of(const aqua::diagnostics::ServerDiagnosticsSnapshot& d)
{
    return d.capture_format.sample_rate != 0 ? d.capture_format.sample_rate
                                             : d.audio_format.sample_rate;
}

const char* capture_source_text(aqua::audio::AudioCaptureSource source)
{
    return (source == aqua::audio::AudioCaptureSource::INPUT_DEVICE) ? kCaptureSources[1]
                                                                    : kCaptureSources[0];
}

const char* route_owner_text(aqua::audio::RouteIntentOwner owner)
{
    switch (owner) {
    case aqua::audio::RouteIntentOwner::None:
        return "跟随系统";
    case aqua::audio::RouteIntentOwner::Application:
        return "应用钉住";
    case aqua::audio::RouteIntentOwner::User:
        return "用户钉住";
    }
    return "未知";
}

const char* bool_text(bool value)
{
    return value ? "是" : "否";
}

// 帧数 → 毫秒。诊断快照里仍有帧单位（块 / 端点 / 时间线欠账），界面只在
// 有采样率时换算成毫秒；采样率未知时返回空串，由调用方决定占位。
std::string ms_from_frames(std::uint64_t frames, std::uint32_t sample_rate)
{
    if (sample_rate == 0) {
        return { };
    }
    return format_ms(static_cast<double>(frames) * 1000.0
        / static_cast<double>(sample_rate));
}

// 时间跨度：短时用 ms，过 1 秒改秒（"20478 ms" 读起来像故障，"20.5 s" 才是
// 人真正想看的量级）。只用于断流/时间线这类可能很长的累计值。
std::string format_span_ms(double ms)
{
    if (!std::isfinite(ms)) {
        return "-";
    }
    if (std::fabs(ms) >= 1000.0) {
        return fmt_text("%.1f s", ms / 1000.0);
    }
    return format_ms(ms);
}

// 会话包时长（ms）：由 core 已解析的帧几何 + 会话采样率回算，**不显示 F 本身**。
double packet_ms_of(const aqua::diagnostics::ServerDiagnosticsSnapshot& d)
{
    if (d.frame_count == 0 || d.audio_format.sample_rate == 0) {
        return 0.0;
    }
    return d.audio_format.duration_ms(d.frame_count);
}

// 延迟账本段名 → 中文。未知段名原样显示，新增段不会因为少一条映射而消失。
const char* ledger_stage_text(const char* name)
{
    if (name == nullptr) {
        return "未知";
    }
    if (std::string_view(name) == "ep") {
        return "采集端点";
    }
    if (std::string_view(name) == "blk") {
        return "采集块";
    }
    if (std::string_view(name) == "lag") {
        return "环积压";
    }
    if (std::string_view(name) == "enc") {
        return "编码";
    }
    return name;
}

ImVec4 phase_color(ServerPhase phase)
{
    switch (phase) {
    case ServerPhase::Running:
        return ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
    case ServerPhase::Failed:
        return semantic_error();
    case ServerPhase::Starting:
    case ServerPhase::Stopping:
        return semantic_warn();
    case ServerPhase::Idle:
    default:
        return ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
    }
}

const char* capture_state_text(aqua::audio::AudioCaptureState state)
{
    using aqua::audio::AudioCaptureState;
    switch (state) {
    case AudioCaptureState::Active:  return "采集中";
    case AudioCaptureState::Silent:  return "静音";
    case AudioCaptureState::Quiescent: return "无数据";
    }
    return "未知";
}

const char* runtime_state_text(aqua::runtime::RuntimeState state)
{
    using aqua::runtime::RuntimeState;
    switch (state) {
    case RuntimeState::Created:  return "已创建";
    case RuntimeState::Starting: return "启动中";
    case RuntimeState::Running:  return "运行中";
    case RuntimeState::Degraded: return "已降级";
    case RuntimeState::Stopping: return "停止中";
    case RuntimeState::Stopped:  return "已停止";
    }
    return "未知";
}

// 统计页面向用户显示；None 在 core 里是"没有错误"，不是一种错误名。
const char* audio_error_text(aqua::audio::AudioError error)
{
    return error == aqua::audio::AudioError::None ? "无"
                                                  : aqua::audio::audio_error_name(error);
}

// ---- 采集设备缓存 ----
// 枚举是毫秒级的系统调用（WASAPI 实测 5–8ms / 6 个设备），只在**停止时**每 3s
// 刷一次；运行中表单禁用，不枚举。
struct DeviceCache {
    std::unique_ptr<aqua::audio::AudioDeviceManager> manager;
    double last_refresh = -100.0;
    double last_error_log_at = -1000.0;
    int source = -1;
};

DeviceCache& device_cache()
{
    static DeviceCache cache;
    return cache;
}

bool parse_port(const char* text, std::uint16_t& out)
{
    if (text == nullptr || *text == '\0') {
        return false;
    }
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (end == text || *end != '\0' || value <= 0 || value > 65535) {
        return false;
    }
    out = static_cast<std::uint16_t>(value);
    return true;
}

// 只接受该族**原生**的 IP 字面量（与 CLI 的 --bind-ipv4/--bind-ipv6 同一约定：
// 不做 DNS；v4-mapped `::ffff:a.b.c.d` 不算原生 v6）。zone id 由
// parse_ip_address 处理（Windows 只认十进制 ifIndex）。
bool parse_ip_literal_for_family(const char* text, aqua::net::IpFamily family,
    asio::ip::address& out)
{
    if (text == nullptr || *text == '\0') {
        return false;
    }
    try {
        out = aqua::net::parse_ip_address(text);
    } catch (const std::exception&) {
        return false;
    }
    return aqua::net::is_native_family(out, family);
}

void setup_main_window_rect()
{
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float menu_bar_h = ImGui::GetFrameHeight();
    const float top = (vp->WorkPos.y > menu_bar_h) ? vp->WorkPos.y : menu_bar_h;
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x, top));
    ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x, vp->WorkPos.y + vp->WorkSize.y - top));
}



bool build_config_from_form(ServerUiState& s, aqua::runtime::ServerRuntimeConfig& out)
{
    const auto fail = [&s](std::string message) {
        // 表单拒绝也要进运行日志：无头回归靠它判"是被表单挡下的，而不是 core 报错"。
        log_warn_fmt("event=gui.form_rejected err=\"{}\"", aqua::log_quote(message));
        s.form_error = std::move(message);
        return false;
    };

    std::uint16_t tcp_port = 0;
    if (!parse_port(s.tcp_port, tcp_port)) {
        return fail("控制面端口必须是 1–65535");
    }

    // 勾选框 = 控制面与 UDP 数据面是否服务该族。未勾选等价于 CLI 的
    // --bind-ipv4/--bind-ipv6 none。
    if (!s.ipv4_enabled && !s.ipv6_enabled) {
        return fail("至少启用一个地址族（控制面与 UDP 数据面共用）：勾选 IPv4 或 IPv6");
    }
    if (s.ipv4_enabled) {
        asio::ip::address address;
        if (!parse_ip_literal_for_family(s.ipv4, aqua::net::IpFamily::V4, address)) {
            return fail("IPv4 绑定地址不是合法的 IPv4 字面量（例如 0.0.0.0）；"
                        "不想服务 IPv4 请取消勾选");
        }
    }
    if (s.ipv6_enabled) {
        asio::ip::address address;
        if (!parse_ip_literal_for_family(s.ipv6, aqua::net::IpFamily::V6, address)) {
            return fail("IPv6 绑定地址不是合法的 IPv6 字面量（例如 ::）；"
                        "不想服务 IPv6 请取消勾选");
        }
        // link-local 目标必须带 zone id，否则内核无法判断走哪块网卡。
        if (address.to_v6().is_link_local()
            && std::string_view(s.ipv6).find('%') == std::string_view::npos) {
            return fail("IPv6 link-local 地址需要 zone id（例如 fe80::1%24）");
        }
    }
    std::uint16_t udp_port = 0;
    if (!parse_port(s.udp_port, udp_port)) {
        return fail("数据面端口必须是 1–65535");
    }

    // 从 CLI 配置出发，只覆盖表单控制的字段：CLI 上没显式列进表单的项
    // （例如 --log-file）继续原样生效；显式列进表单的项由下面逐项覆盖。
    out = s.config;

    out.tcp_port = tcp_port;
    out.ipv4 = s.ipv4_enabled ? s.ipv4 : std::string();
    out.ipv6 = s.ipv6_enabled ? s.ipv6 : std::string();
    out.udp_port = udp_port;
    // GUI 的输入全是毫秒：F 由 core 按「默认编码 + 默认打包时长 + 会话采样率」
    // 派生。即使 CLI 传了开发用的 --audio-packet-frames，也不让它从 GUI 路径生效。
    out.packet_frames = 0;
    out.default_codec = (s.codec_index == 1) ? aqua::audio::MediaCodecKind::Opus
                                             : aqua::audio::MediaCodecKind::Pcm;

    // ---- 默认编码 / 允许协商的编码 ----
    out.allow_pcm_connection = s.allow_pcm;
    out.allow_opus_connection = s.allow_opus;
    if (!out.allow_pcm_connection && !out.allow_opus_connection) {
        return fail("至少允许一种编码（PCM 或 Opus）");
    }
    if (out.default_codec == aqua::audio::MediaCodecKind::Pcm && !out.allow_pcm_connection) {
        return fail("默认编码是 PCM，必须允许 PCM；想关掉它请先把默认编码切成 Opus");
    }
    if (out.default_codec == aqua::audio::MediaCodecKind::Opus && !out.allow_opus_connection) {
        return fail("默认编码是 Opus，必须允许 Opus；想关掉它请先把默认编码切成 PCM");
    }

    // ---- 默认打包时长（毫秒）----
    if (!std::isfinite(s.default_pcm_packet_ms) || s.default_pcm_packet_ms <= 0.0
        || s.default_pcm_packet_ms > aqua::config::UDP_AUDIO_MAX_PACKET_MS) {
        return fail(fmt_text("PCM 默认打包时长必须在 0–%g ms 之间（不含 0）",
            aqua::config::UDP_AUDIO_MAX_PACKET_MS));
    }
    const bool opus_ms_ok = std::any_of(std::begin(kOpusPacketMsMenu), std::end(kOpusPacketMsMenu),
        [&s](double candidate) { return std::fabs(s.default_opus_packet_ms - candidate) < 1e-9; });
    if (!opus_ms_ok) {
        return fail("Opus 默认打包时长只接受 2.5 / 5 / 10 / 20 ms");
    }
    out.default_pcm_packet_duration_ms = s.default_pcm_packet_ms;
    out.default_opus_packet_duration_ms = s.default_opus_packet_ms;
    const bool opus_kbps_ok = std::any_of(std::begin(kOpusBitrateMenu),
        std::end(kOpusBitrateMenu),
        [&s](std::uint32_t candidate) { return s.default_opus_kbps == candidate; });
    if (!opus_kbps_ok) {
        return fail("默认 Opus 码率只接受 32 / 64 / 80 / 96 / 128 / 160 / 192 / 256 / 320 kbps");
    }
    out.default_opus_bitrate_kbps = s.default_opus_kbps;

    // ---- 会话存活 ----
    if (s.session_timeout_ms == 0) {
        return fail("会话超时必须大于 0 ms");
    }
    if (s.session_reap_interval_ms == 0) {
        return fail("清理扫描周期必须大于 0 ms");
    }
    out.session_timeout = std::chrono::milliseconds(s.session_timeout_ms);
    out.session_reap_interval = std::chrono::milliseconds(s.session_reap_interval_ms);

    // ---- 音频格式 ----
    if (s.follow_format) {
        out.format.reset();
    } else {
        aqua::audio::AudioFormat format;
        format.encoding = kEncodings[std::clamp(s.encoding_index, 0, kEncodingCount - 1)].encoding;
        format.channels = static_cast<std::uint32_t>(std::clamp(s.channels, 1, 64));
        format.sample_rate = static_cast<std::uint32_t>(std::clamp(s.sample_rate, 1, 768000));
        if (!format.is_valid()) {
            return fail("音频格式不合法：声道 1–64、采样率 1–768000");
        }
        if (out.default_codec == aqua::audio::MediaCodecKind::Opus) {
            // 采集格式可以是 44.1k 等设备原生率，core 会在会话边界 SRC 到 48k；
            // GUI 只拒绝 Opus 编码器本身不支持的声道/位深。
            if (format.channels > 2) {
                return fail("Opus 只支持 1–2 声道");
            }
            if (format.encoding != aqua::audio::AudioEncoding::PCM_S16LE
                && format.encoding != aqua::audio::AudioEncoding::PCM_F32LE) {
                return fail("Opus 只接受 PCM S16LE 或 F32LE 输入");
            }
        }
        out.format = format;

        // 显式格式下可以当场算出打包时长是否可表达（core 也会拒绝，但它的
        // 报错只提 frame_count，对 GUI 用户不可读）。F 只在这里内部用一次。
        const double duration_ms = (out.default_codec == aqua::audio::MediaCodecKind::Opus)
            ? s.default_opus_packet_ms
            : s.default_pcm_packet_ms;
        auto geometry_format = format;
        if (out.default_codec == aqua::audio::MediaCodecKind::Opus) {
            geometry_format.sample_rate = aqua::config::DEFAULT_AUDIO_SAMPLE_RATE;
        }
        const std::uint32_t frames = aqua::audio::frame_count_for_duration(
            geometry_format, duration_ms);
        if (frames < aqua::config::MIN_FRAMES_PER_SLOT) {
            return fail(fmt_text("默认打包时长 %g ms 在当前格式下不足 %u 个采样帧；"
                                 "请加大时长或提高采样率",
                duration_ms, aqua::config::MIN_FRAMES_PER_SLOT));
        }
        if (format.bytes_for_frames(frames) > aqua::config::UDP_AUDIO_MAX_FRAME_BYTES) {
            return fail(fmt_text("默认打包时长 %g ms 在当前格式下单帧超过 %zu 字节上限；"
                                 "请减小时长、采样率或声道数",
                duration_ms, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES));
        }
        if (out.default_codec == aqua::audio::MediaCodecKind::Opus
            && !aqua::audio::is_product_opus_frame_count(frames)) {
            return fail("Opus 默认打包时长只接受 2.5 / 5 / 10 / 20 ms");
        }
    }

    out.capture.source = (s.capture_source == 1)
        ? aqua::audio::AudioCaptureSource::INPUT_DEVICE
        : aqua::audio::AudioCaptureSource::OUTPUT_LOOPBACK;
    if (s.pin_device && s.pinned_device_id.empty()) {
        return fail("勾选了「固定使用此设备」，但没有选择具体设备");
    }
    out.capture.route = (s.pin_device && !s.pinned_device_id.empty())
        ? aqua::audio::AudioRoute::pin(aqua::audio::AudioDeviceId(s.pinned_device_id))
        : aqua::audio::AudioRoute::follow_system();
    out.capture.format.reset(); // 与 CLI 一致：采集侧用设备默认格式
    return true;
}

// ---- 表格 / 文本助手 ----
// 与 client 统计页同一套观感：左列固定宽标签，右列等宽数字。
bool begin_stat_table(const char* id, float label_width = 96.0f)
{
    if (!ImGui::BeginTable(id, 2,
            ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchSame)) {
        return false;
    }
    ImGui::TableSetupColumn("key", ImGuiTableColumnFlags_WidthFixed, label_width);
    ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    return true;
}

// 语义色是**按主题现算的值**（semantic_warn() 返回 ImVec4，不是引用），
// 而 stat_row 要的是一个指针。这里缓存到函数局部 static 再取址：调用点与使用点
// 之间没有任何其他地方改主题，安全且不用在每个调用点写一行局部变量。
const ImVec4* tone_warn()
{
    static ImVec4 color;
    color = semantic_warn();
    return &color;
}

const ImVec4* tone_error()
{
    static ImVec4 color;
    color = semantic_error();
    return &color;
}

void stat_row(const ServerUiState& s, const char* key, const std::string& value,
    const ImVec4* color = nullptr)
{
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(key);
    ImGui::TableNextColumn();
    const float mono_px = mono_size_for(s.font_size);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + mono_baseline_dy_for(s.font_mono, mono_px));
    ImGui::PushFont(s.font_mono, mono_px);
    if (color != nullptr) {
        ImGui::TextColored(*color, "%s", value.c_str());
    } else {
        ImGui::TextUnformatted(value.c_str());
    }
    ImGui::PopFont();
}

std::string device_label(const ServerUiState& s, const std::string& id)
{
    for (const auto& device : s.devices) {
        if (device.id == id) {
            return device.name;
        }
    }
    return id; // 设备已拔出：显示 id 原文，比"音频设备"有信息量
}

// ---- 音频格式行（与 client 遥测面板第一行同形）----
// 灰色标签 + 等宽格式串，一行读完；宽度不够时裁切，靠 tooltip 补全。
// 值本身由调用方给（未运行时是 "-" 占位），这里只负责排版，不判断阶段。
void draw_format_line(const ServerUiState& s, const std::string& value)
{
    ImGui::TextDisabled("会话格式");
    const float avail = std::max(48.0f, ImGui::GetWindowContentRegionMax().x - kValueX);

    const float mono_px = mono_size_for(s.font_size);
    const float dy = mono_baseline_dy_for(s.font_mono, mono_px);

    ImGui::SameLine(kValueX);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + dy);

    ImGui::PushFont(s.font_mono, mono_px);
    const bool clipped = ImGui::CalcTextSize(value.c_str()).x > avail;
    ImGui::PopFont();

    if (clipped) {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::PushClipRect(p, ImVec2(p.x + avail, p.y + ImGui::GetTextLineHeight() + 2.0f), true);
    }
    ImGui::PushFont(s.font_mono, mono_px);
    ImGui::TextUnformatted(value.c_str());
    ImGui::PopFont();
    if (clipped) {
        ImGui::PopClipRect();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("服务端会话格式：编码 / 采样率 / 声道 / 编码输入 / 每包时长。\n"
                          "%s\n"
                          "PCM 会话的码率由格式直接决定；Opus 的实际码率由客户端协商。\n"
                          "客户端连上后自动跟随，不用手动配；想换格式去 设置 → 高级。",
            value.c_str());
    }
}

// ---- 读数行：标签灰、值等宽，值列与音频格式行对齐 ----
// 这张卡不用表格：四行读数 + 一行格式属于同一份"规格"，表格的横竖线只会把它
// 切成两半、还和外框凑成两层框。分隔交给行距与标签列。
// tip 非空时整行（标签或值）悬停都能看到解释——主页上这些数字对不熟悉的用户
// 不直观，提示要写成大白话（用户 2026-11-06："提示尽量通俗易懂"）。
void stat_line(const ServerUiState& s, const char* label, const std::string& value,
    const ImVec4* color = nullptr, const char* tip = nullptr)
{
    const float mono_px = mono_size_for(s.font_size);
    const float dy = mono_baseline_dy_for(s.font_mono, mono_px);

    ImGui::TextDisabled("%s", label);
    if (tip != nullptr && ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", tip);
    }
    ImGui::SameLine(kValueX);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + dy);
    ImGui::PushFont(s.font_mono, mono_px);
    if (color != nullptr) {
        ImGui::PushStyleColor(ImGuiCol_Text, *color);
    }
    ImGui::TextUnformatted(value.c_str());
    if (color != nullptr) {
        ImGui::PopStyleColor();
    }
    ImGui::PopFont();
    if (tip != nullptr && ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", tip);
    }
}

// ---- 服务参数卡片 ----
void draw_config_card(ServerUiState& s)
{
    const ServerSnapshot& snap = s.snapshot;
    const bool live = (snap.phase == ServerPhase::Running);
    const bool busy = (snap.phase == ServerPhase::Starting || snap.phase == ServerPhase::Stopping);
    const bool editable = !live && !busy;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
    ImGui::BeginChild("##srv_config", ImVec2(0.0f, 0.0f),
        ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);

    ImGui::BeginDisabled(!editable);

    // ---- 两个端口（标签一行、输入一行）----
    // 地址不在这里：它按族在下面那张表里配，且**两条面共用同一个地址**。
    if (ImGui::BeginTable("##ports", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("tcp", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("udp", ImGuiTableColumnFlags_WidthStretch, 1.0f);

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextUnformatted("TCP 端口（控制面）");
        ImGui::TableNextColumn();
        ImGui::TextUnformatted("UDP 端口（数据面）");

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputText("##tcp_port", s.tcp_port, sizeof(s.tcp_port),
            ImGuiInputTextFlags_CharsDecimal);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("控制面端口，客户端「连接」页填的就是它。默认 50051。\n"
                              "服务运行中只读，停止服务后可修改。");
        }
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputText("##udp_port", s.udp_port, sizeof(s.udp_port),
            ImGuiInputTextFlags_CharsDecimal);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("数据面 UDP 端口，IPv4 与 IPv6 共用。默认 50051（与控制面同号）。\n"
                              "服务运行中只读，停止服务后可修改。");
        }
        ImGui::EndTable();
    }

    // ---- 网络族：控制面 + UDP 数据面逐族勾选与绑定地址 ----
    // 勾选框 = 是否服务该族（等价 CLI 的 --bind-ipv4/--bind-ipv6 none）。留空不再表示
    // "关闭"：两种表达方式并存时，界面上的空字符串到底算不算关，没人说得清。
    if (ImGui::BeginTable("##udp_bind", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("fam", ImGuiTableColumnFlags_WidthFixed, 78.0f);
        ImGui::TableSetupColumn("bind", ImGuiTableColumnFlags_WidthStretch, 1.0f);

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::Checkbox("IPv4", &s.ipv4_enabled);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("控制面与 UDP 数据面都服务 IPv4 客户端。\n"
                              "取消勾选表示只开 IPv6（CLI 的 --bind-ipv4 none）。");
        }
        ImGui::TableNextColumn();
        ImGui::BeginDisabled(!s.ipv4_enabled);
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##udp_v4", "0.0.0.0", s.ipv4, sizeof(s.ipv4));
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("控制面与 UDP 数据面的 IPv4 socket 都使用此绑定地址。\n"
                              "0.0.0.0 表示所有 IPv4 网卡。");
        }

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::Checkbox("IPv6", &s.ipv6_enabled);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("控制面与 UDP 数据面都服务 IPv6 客户端（v6-only socket）。\n"
                              "取消勾选表示只开 IPv4。");
        }
        ImGui::TableNextColumn();
        ImGui::BeginDisabled(!s.ipv6_enabled);
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##udp_v6", "::", s.ipv6, sizeof(s.ipv6));
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("控制面与 UDP 数据面的 IPv6 socket 都使用此绑定地址。\n"
                              ":: 表示所有 IPv6 网卡。");
        }
        ImGui::EndTable();
    }

    // ---- 采集来源 + 采集设备（并排：同一个决定的两半）----
    // 下拉框永远表示**意图**（跟随系统 / 钉住某个 id）；运行中"实际打开的是哪个"
    // 由下面那行「当前捕获：…」回答——两者在跟随系统时本来就可能不同。
    std::string current_label = kFollowSystemLabel;
    if (s.pin_device && !s.pinned_device_id.empty()) {
        current_label = device_label(s, s.pinned_device_id);
    }

    if (ImGui::BeginTable("##cap_pick", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("src", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("dev", ImGuiTableColumnFlags_WidthStretch, 1.7f);

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextUnformatted("采集来源");
        ImGui::TableNextColumn();
        ImGui::TextUnformatted("采集设备");

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##cap_source",
                kCaptureSources[std::clamp(s.capture_source, 0, kCaptureSourceCount - 1)])) {
            for (int i = 0; i < kCaptureSourceCount; ++i) {
                if (ImGui::Selectable(kCaptureSources[i], s.capture_source == i)) {
                    if (s.capture_source != i) {
                        s.capture_source = i;
                        // 方向变了，固定的设备就不再属于这个列表：退回跟随系统。
                        s.pin_device = false;
                        s.pinned_device_id.clear();
                    }
                }
            }
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", s.capture_source == 1
                    ? "输入设备录麦克风，需要 INPUT 设备。"
                    : "loopback 录系统输出，需要 OUTPUT 设备。");
        }

        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##cap_device", current_label.c_str())) {
            if (ImGui::Selectable(kFollowSystemLabel, !s.pin_device)) {
                s.pin_device = false;
                s.pinned_device_id.clear();
            }
            for (const auto& device : s.devices) {
                if (device.id.empty()) {
                    continue;
                }
                const bool selected = s.pin_device && s.pinned_device_id == device.id;
                // 选具体设备 = 钉住它（与 client 一致：选完不用再勾一次）。
                if (ImGui::Selectable(device.name.c_str(), selected)) {
                    s.pin_device = true;
                    s.pinned_device_id = device.id;
                }
            }
            if (s.devices.empty()) {
                ImGui::TextDisabled("（未枚举到设备）");
            }
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered()) {
            if (live) {
                ImGui::SetTooltip("本次运行锁定的采集设备（启动前选的）；\n"
                                  "实际打开的是哪个见下面那行「当前捕获」。");
            } else if (s.devices.empty()) {
                ImGui::SetTooltip("%s", s.capture_source == 1
                        ? "没有枚举到输入设备：输入采集需要至少一个 INPUT 设备。"
                        : "没有枚举到 loopback 输出设备：需要至少一个 OUTPUT 设备。");
            } else {
                ImGui::SetTooltip("选具体设备即钉住它；钉住的设备消失时 server 会直接停止\n"
                                  "（不做静默换源）。");
            }
        }
        if (!s.enumeration_error.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, semantic_warn());
            ImGui::TextWrapped("设备枚举失败：%s（%s）", s.enumeration_error.c_str(),
                s.devices.empty() ? "保留当前选择" : "保留上次成功列表与当前选择");
            ImGui::PopStyleColor();
        }
        ImGui::EndTable();
    }

    // ---- 固定使用此设备（右对齐；运行中把"当前捕获"写在它左边）----
    const ImGuiStyle& st = ImGui::GetStyle();
    const float pin_w = ImGui::GetFrameHeight() + st.ItemInnerSpacing.x
        + ImGui::CalcTextSize("固定使用此设备").x;

    if (live) {
        // 与 client 的「当前输出：…」同一形状：实际设备在左、勾选框贴右缘。
        // 诊断线程死后不展示冻结的旧设备读数。
        std::string actual_id;
        if (snap.diagnostics_live) {
            actual_id = snap.diag.capture_switch.active_device_id;
            if (actual_id.empty()) {
                actual_id = snap.diag.capture_switch.requested_device_id;
            }
        }
        const std::string text = snap.diagnostics_live
            ? "当前捕获：" + (actual_id.empty() ? std::string(kFollowSystemLabel)
                                                : device_label(s, actual_id))
            : std::string("当前捕获：诊断不可用");
        const float avail = std::max(60.0f,
            ImGui::GetContentRegionAvail().x - pin_w - st.ItemSpacing.x * 2.0f);
        const bool clipped = ImGui::CalcTextSize(text.c_str()).x > avail;
        if (clipped) {
            const ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::PushClipRect(p, ImVec2(p.x + avail, p.y + ImGui::GetTextLineHeight() + 2.0f),
                true);
        }
        ImGui::TextDisabled("%s", text.c_str());
        if (clipped) {
            ImGui::PopClipRect();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", text.c_str());
        }
        ImGui::SameLine(0.0f, 0.0f);
        set_cursor_right_x(pin_w);
    } else {
        set_cursor_right_x(pin_w);
    }

    // 没选具体设备时"钉住"无对象可钉：禁用而不是让它看起来可点（点了也不生效）。
    const bool pin_possible = !s.pinned_device_id.empty();
    ImGui::BeginDisabled(!pin_possible);
    if (ImGui::Checkbox("固定使用此设备", &s.pin_device)) {
        if (!s.pin_device) {
            // 取消固定 = 真的跟随系统：下拉同步回到「系统默认（跟随）」，
            // 否则勾选框与下拉框的状态会互相矛盾。
            s.pinned_device_id.clear();
        }
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (!pin_possible) {
            ImGui::SetTooltip("先在上面选一个具体设备，才能钉住它。");
        } else {
            ImGui::SetTooltip("勾选表示钉住下拉所选设备（设备消失则停止服务）；\n"
                              "不勾表示跟随系统默认的该方向设备。");
        }
    }

    ImGui::EndDisabled();

    // ---- 大按钮：与 client 的连接按钮同一套位置语言（卡片底部、整行宽、较大字号）----
    const bool running = (live || snap.phase == ServerPhase::Starting);
    const char* action = running ? "停止服务" : "启动服务";
    ImGui::BeginDisabled(snap.phase == ServerPhase::Stopping);
    ImGui::PushFont(ImGui::GetFont(), ImGui::GetFontSize() * 1.25f);
    if (ImGui::Button(action, ImVec2(-FLT_MIN, 46.0f))) {
        toggle_server(s);
    }
    ImGui::PopFont();
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (snap.phase == ServerPhase::Stopping) {
            ImGui::SetTooltip("正在停止服务，请等待当前会话与音频设备释放。");
        } else {
            ImGui::SetTooltip(running ? "停止采集并断开所有客户端；当前会话参数会在停止后解锁。"
                                      : "按当前参数启动采集与 UDP 服务；运行中的参数不可修改。");
        }
    }

    // ---- 错误行：在大按钮的下面开一行，不放在卡片顶部 ----
    // 表单校验失败（form_error）与运行时启动失败/降级终止（status_detail）共用
    // 这一行。放顶部会让整张卡变高、下面所有内容一起下沉——错误恰恰是"点按钮
    // 之后"发生的事，紧跟着按钮出现在语义上也顺。没有错误时这一行完全不占位。
    if (!s.form_error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, semantic_error());
        ImGui::TextWrapped("无法启动：%s", s.form_error.c_str());
        ImGui::PopStyleColor();
    } else if (snap.phase == ServerPhase::Failed && !snap.status_detail.empty()) {
        // 启动失败/运行时降级终止的原因不能只藏在状态栏 tooltip 里：异常的当下
        // 这一行就是用户最想看的东西。
        ImGui::PushStyleColor(ImGuiCol_Text, semantic_error());
        ImGui::TextWrapped("%s", snap.status_detail.c_str());
        ImGui::PopStyleColor();
    }

    ImGui::EndChild();
    ImGui::PopStyleVar();
}

// ---- 运行信息：一份"这次运行在传什么、采得怎么样"的规格 ----
// 上半是会话契约（音频格式，一次运行内不变），下半是采集的四行读数。
// 整张卡只有一列对齐轴（kValueX）：值一律等宽、左缘齐平，扫一眼就是一条竖线；
// 不铺表格线——那是统计页的事，主页面要的是"读得下去"而不是"看得全"。
void draw_runtime_card(ServerUiState& s)
{
    const ServerSnapshot& snap = s.snapshot;
    const bool live = snap.diagnostics_live;
    const auto& d = snap.diag;
    const auto& r = snap.rates;

    // 统一的值/颜色包装：没在跑的时候一律是 "-"，不写句子、不写 0。
    const auto text = [live](std::string value) {
        return (live && !value.empty()) ? std::move(value) : std::string(kDash);
    };
    const auto tone = [live](bool condition, const ImVec4* color) {
        return (live && condition) ? color : nullptr;
    };

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
    ImGui::BeginChild("##runtime_card", ImVec2(0.0f, 0.0f),
        ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);

    const float btn_w = ImGui::CalcTextSize("统计…").x + ImGui::GetStyle().FramePadding.x * 2.0f;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("运行信息");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("这次运行在传什么、采得怎么样、发得出去吗。\n"
                          "下面每一行都可以悬停看解释。");
    }
    same_line_right(btn_w);
    if (ImGui::Button("统计…")) {
        s.settings_tab = kSettingsStats;
        s.show_settings = true;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("打开 设置 → 统计（会话 / 采集 / 队列 / 分发 / 网络的完整计数）");
    }
    ImGui::Separator();
    if (snap.phase == ServerPhase::Running && !snap.diagnostics_live) {
        if (!snap.diagnostics_error.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, semantic_error());
            ImGui::TextWrapped("诊断已停止：%s", snap.diagnostics_error.c_str());
            ImGui::PopStyleColor();
        } else {
            ImGui::TextDisabled("正在收集诊断数据…");
        }
        ImGui::Separator();
    }

    // ---- 音频格式（一行）----
    // 字段顺序与 client 的音频格式行一致：编码 / 采样率 / 声道 / 码率 / 每包时长。
    // PCM 时码率就是线上码率；Opus 的码率由协商决定，不拿 PCM 字节数硬算。
    std::string format_line;
    if (d.audio_format.sample_rate > 0) {
        const bool opus = (d.codec == aqua::audio::MediaCodecKind::Opus);
        format_line = std::string(codec_text(d.codec)) + " / "
            + format_sample_rate(static_cast<int>(d.audio_format.sample_rate)) + " / "
            + format_channels(static_cast<int>(d.audio_format.channels)) + " / "
            + encoding_name_of(d.audio_format.encoding);
        if (!opus) {
            const std::uint32_t bytes_per_frame = d.audio_format.frame_bytes();
            if (bytes_per_frame > 0) {
                format_line += fmt_text(" / %u kbps",
                    bytes_per_frame * d.audio_format.sample_rate * 8 / 1000);
            }
        }
        if (const double packet_ms = packet_ms_of(d); packet_ms > 0.0) {
            format_line += " / 每包 " + format_ms(packet_ms);
        }
    }
    draw_format_line(s, text(format_line));
    if (live && !d.disabled_codec_detail.empty()) {
        stat_line(s, "协商能力", text(fmt_text("PCM %s / Opus %s",
            d.allow_pcm_connection ? "开" : "关", d.allow_opus_connection ? "开" : "关")),
            tone(!d.allow_opus_connection, tone_warn()),
            d.disabled_codec_detail.c_str());
    }

    // ---- 采集读数（四行；不设小标题，行名自己说得清）----
    // 采集块/端点/恢复欠账/重采样丢弃属于设备格式；时间线跳帧属于会话格式。
    const std::uint32_t capture_rate = capture_rate_of(d);
    std::string state = capture_state_text(d.capture.state);
    state += " / " + format_rate(r.capture_fps) + " 帧/秒";
    if (capture_rate > 0) {
        state += "（期望 " + format_rate(capture_rate) + "）";
    }
    const bool quiescent = (d.capture.state == aqua::audio::AudioCaptureState::Quiescent)
        || (d.capture.current_quiescent_ms > 0);
    stat_line(s, "状态", text(state), tone(quiescent, tone_error()),
        "采集端现在有没有在干活。\n"
        "采集中：正常在录；静音：有数据但全是静音（系统没在放声音）；\n"
        "无数据：拿不到音频（设备被占用、被拔掉或驱动异常）。\n"
        "后面括号是期望值：实测帧率应当和采样率差不多，差太多说明采集不稳。");

    // 块/端点缓冲内部都是帧，这里换算成毫秒给用户看（用采集设备采样率，
    // 不是 Opus 会话固定的 48 kHz）。
    const std::uint32_t sample_rate = capture_rate;
    const std::uint32_t session_rate = d.audio_format.sample_rate != 0
        ? d.audio_format.sample_rate
        : capture_rate;
    std::string blocks;
    if (d.capture.packet_frames_last > 0) {
        const std::string last_ms = ms_from_frames(d.capture.packet_frames_last, sample_rate);
        blocks = last_ms.empty() ? fmt_text("块 %u 帧", d.capture.packet_frames_last)
                                 : "块 " + last_ms;
        if (d.capture.packet_frames_min > 0) {
            const std::string min_ms = ms_from_frames(d.capture.packet_frames_min, sample_rate);
            const std::string max_ms = ms_from_frames(d.capture.packet_frames_max, sample_rate);
            if (!min_ms.empty() && !max_ms.empty()) {
                blocks += "（" + min_ms + " – " + max_ms + "）";
            } else {
                blocks += fmt_text("（%u–%u 帧）", d.capture.packet_frames_min,
                    d.capture.packet_frames_max);
            }
        }
    }
    if (d.capture.endpoint_buffer_frames > 0) {
        if (!blocks.empty()) {
            blocks += " / ";
        }
        const std::string endpoint_ms
            = ms_from_frames(d.capture.endpoint_buffer_frames, sample_rate);
        blocks += endpoint_ms.empty() ? fmt_text("端点 %u 帧", d.capture.endpoint_buffer_frames)
                                      : "端点 " + endpoint_ms;
    }
    stat_line(s, "块 / 端点", text(blocks), nullptr,
        "每次从系统拿到多少音频（括号里是最近的最小–最大），以及采集端点的缓冲区有多大。\n"
        "都换算成毫秒显示：端点缓冲越大，采集侧延迟下限越高。");

    // ---- 分发：采到了 ≠ 发出去了 ----
    // 上面几行都是采集侧，回答"有没有采到"；没有客户端时 dispatcher 会整帧跳过
    // （编码 / 广播都是 0），所以"采到"不等于"客户端听得到"。这一行是主页上唯一
    // 回答"发出去没有、占多少带宽"的读数。发送量还受客户端数量、Opus 码率和
    // 协议开销影响，不能直接等同于会话音频的标称码率。
    std::string dispatch;
    const std::size_t connected_clients = static_cast<std::size_t>(std::count_if(
        snap.sessions.begin(), snap.sessions.end(),
        [](const SessionRow& row) { return row.connected; }));
    if (live) {
        dispatch = format_rate(r.broadcast_fps) + " 帧/秒 / "
            + format_rate(r.tx_pps_total()) + " 包/秒";
        const double kbps = r.tx_bytes_per_s * 8.0 / 1000.0;
        if (kbps > 0.0) {
            dispatch += (kbps >= 1000.0) ? " / " + fmt_text("%.1f Mbps", kbps / 1000.0)
                                         : " / " + fmt_text("%.0f kbps", kbps);
        }
        if (connected_clients == 0) {
            dispatch += "（无客户端）";
        }
    }
    // 有已建立 UDP association 的客户端却一个包都没发出去才是故障；
    // Created（TCP 已连、还没收到首个 heartbeat）不发是正常状态，不标色。
    const bool not_sending = live && connected_clients > 0 && r.tx_pps_total() < 1.0;
    stat_line(s, "分发", text(dispatch), tone(not_sending, tone_error()),
        "服务端有没有真的把声音发出去：每秒广播多少帧、发出多少个包、占多少带宽。\n"
        "没有已建立连接的客户端时这里是 0（不发无用包，正常）；有客户端却是 0 才说明发不出去。\n"
        "发送量是所有客户端的总和；Opus 码率、客户端数量及协议开销都会影响它。");

    const auto worst = std::max(d.capture.current_quiescent_ms, d.capture.max_quiescent_ms);
    stat_line(s, "断流",
        text(fmt_text("%llu 次 / 当前 %s / 最长 %s",
            static_cast<unsigned long long>(d.capture.quiescent_events),
            format_span_ms(static_cast<double>(d.capture.current_quiescent_ms)).c_str(),
            format_span_ms(static_cast<double>(worst)).c_str())),
        tone(quiescent, tone_warn()),
        "采集端没拿到数据的次数与时长。\n"
        "理想值是 0 次；出现次数说明采集被系统打断过（切设备、系统忙），\n"
        "这期间客户端会自行掩盖/静音。当前 > 0 表示此刻还在断流。");

    std::string timeline;
    if (sample_rate > 0) {
        timeline = "恢复欠账 "
            + format_span_ms(static_cast<double>(d.capture.last_resume_gap_frames) * 1000.0
                / static_cast<double>(sample_rate));
    } else {
        timeline = fmt_text("恢复欠账 %llu 帧", d.capture.last_resume_gap_frames);
    }
    timeline += " / 时间线缺口 " + format_span_ms(d.capture.last_timeline_gap_ms);
    if (d.capture.timeline_skipped_frames > 0) {
        if (session_rate > 0) {
            timeline += " / 跳过 "
                + format_span_ms(static_cast<double>(d.capture.timeline_skipped_frames) * 1000.0
                    / static_cast<double>(session_rate));
        } else {
            timeline += fmt_text(" / 跳过 %llu 帧", d.capture.timeline_skipped_frames);
        }
    }
    if (d.capture.resample_dropped_frames > 0) {
        if (sample_rate > 0) {
            timeline += " / 重采样丢弃 "
                + format_span_ms(static_cast<double>(d.capture.resample_dropped_frames) * 1000.0
                    / static_cast<double>(sample_rate));
        } else {
            timeline += fmt_text(" / 重采样丢弃 %llu 帧",
                d.capture.resample_dropped_frames);
        }
    }
    timeline += fmt_text(" / 不连续 %llu",
        static_cast<unsigned long long>(d.capture.data_discontinuity_events));
    stat_line(s, "时间线", text(timeline), nullptr,
        "恢复欠账：采集后端报的「源停顿后时间线前进了多少」（已换算成毫秒）；\n"
        "时间线缺口：时间线自己按系统时钟补进时间戳的空洞；\n"
        "跳过：累计跳过的源内容时长；不连续：系统告知音频流被重建的次数。\n"
        "几个数不同源，不能相加；偶尔出现正常，持续增长说明采集跟不上。");

    ImGui::EndChild();
    ImGui::PopStyleVar();
}

// ---- 会话：页面下半部分的弹性区域 ----
// 卡片吃满剩余高度：会话列表是"会长"的那一块，让它吸收窗口余量，页面底部就不会
// 剩一块没归属的空白；行多了在表内滚动，页面本身不动。
// 表格只画内部横竖分隔线（外框由卡片负责）：两张框套在一起时，8px 的间隙看起来
// 像"没对齐"，而不是"留白"。
void draw_sessions(const ServerUiState& s)
{
    const ServerSnapshot& snap = s.snapshot;
    const auto& rows = snap.sessions;

    const float pad_x = 12.0f;
    const float pad_y = 10.0f;
    // 减去 2px：卡片自己也要占边框的那一点高度，否则页面会多出一条滚动条。
    // 下限 160 = 标题行 + 表头 + **3 行数据** + 内边距（实测默认字号下：卡片顶到
    // 第一行数据 72px，行高 24px，底部留白 10px）。窗口高度不够时宁可让整页滚动，
    // 也不要把会话表压成"只剩表头"的一条缝——曾经的下限是 96（≈1 行），窗口一矮，
    // 已连接的客户端那一行就被顶出卡片，看着像"没连上"（用户 2026-11-06）。
    // 窗口够高时这张卡照旧吃满剩余高度（会话行多时在表内滚动，页面不动）。
    const float card_h = std::max(ImGui::GetContentRegionAvail().y - 2.0f, 160.0f);

    // 永远渲染：没有会话（或服务没跑）时表里给一行 "-"，不用整句话占位。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad_x, pad_y));
    ImGui::BeginChild("##sessions_card", ImVec2(0.0f, card_h), ImGuiChildFlags_Borders);

    // 标题行：左「会话」，右数量。数量是"此刻有多少条"，与表里的行一一对应。
    // 会话列表也来自诊断线程；线程异常时不能把旧列表冒充实时会话。
    const std::string count = snap.diagnostics_live ? fmt_text("%zu 个", rows.size())
                                                    : std::string(kDash);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("会话");
    same_line_right(ImGui::CalcTextSize(count.c_str()).x);
    ImGui::TextDisabled("%s", count.c_str());
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("SessionManager 里存活的会话数（Created 等首包 + Connected）");
    }
    ImGui::Separator();

    // 空态只画"表头 + 一行占位"，表格按内容自适应高度，卡片剩余部分留白——
    // 满高表格的内部竖线会把整片空白切成格子，看起来像"坏掉的表"（用户实测）。
    // 有会话时才铺满并滚动。
    const bool empty = !snap.diagnostics_live || rows.empty();
    // 窗口被拖到极矮时 avail 可能为负：BeginTable 的 outer_size 不接受负值。
    const float avail_h = ImGui::GetContentRegionAvail().y;
    const float table_h = empty
        ? 0.0f // 0 = BeginTable 按内容自适应（表头 + 一行）
        : (avail_h > 0.0f ? avail_h : 0.0f);
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV
        | ImGuiTableFlags_BordersInnerH
        | (empty ? ImGuiTableFlags_None : ImGuiTableFlags_ScrollY)
        | ImGuiTableFlags_ScrollX
        | ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##sessions", 7, flags, ImVec2(0.0f, table_h))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        // 列序：会话号 → 客户端名 → 流格式 → 地址 → 族 → 状态 → 存活。
        // 名字紧跟在会话号后面（"这是谁"比"它连在哪"更常被问）；「最近活跃」已去掉
        // （用户 2026-11-06：没有必要显示），省下的宽度给名字列。
        ImGui::TableSetupColumn("会话", ImGuiTableColumnFlags_WidthFixed, 88.0f);
        ImGui::TableSetupColumn("客户端名", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("流格式", ImGuiTableColumnFlags_WidthStretch, 3.2f);
        ImGui::TableSetupColumn("地址", ImGuiTableColumnFlags_WidthStretch, 1.6f);
        ImGui::TableSetupColumn("族", ImGuiTableColumnFlags_WidthFixed, 42.0f);
        ImGui::TableSetupColumn("状态", ImGuiTableColumnFlags_WidthFixed, 78.0f);
        ImGui::TableSetupColumn("存活", ImGuiTableColumnFlags_WidthFixed, 66.0f);
        ImGui::TableHeadersRow();

        if (empty) {
            ImGui::TableNextRow();
            for (int col = 0; col < 7; ++col) {
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(kDash);
            }
        } else {
            for (const SessionRow& row : rows) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", static_cast<unsigned>(row.id));
                ImGui::TableNextColumn();
                if (row.name.empty()) {
                    ImGui::TextDisabled("未上报");
                } else {
                    ImGui::TextUnformatted(row.name.c_str());
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("客户端在 Connect 里自报的名字（client_name，1–128 字节）\n%s",
                            row.name.c_str());
                    }
                }
                ImGui::TableNextColumn();
                const std::string stream = session_stream_summary(row);
                if (!row.stream_known) {
                    ImGui::TextDisabled("%s", kDash);
                } else {
                    ImGui::TextUnformatted(stream.c_str());
                }
                if (ImGui::IsItemHovered()) {
                    if (!row.stream_known) {
                        ImGui::SetTooltip("该会话尚未协商流，或流已释放。");
                    } else {
                        ImGui::SetTooltip("客户端实际协商的流格式：\n%s\n"
                                          "F=%u 帧 / stream_id=%u / ssrc=0x%08X",
                            stream.c_str(), row.packet_frames, row.stream_id, row.ssrc);
                    }
                }
                ImGui::TableNextColumn();
                if (row.endpoint.empty()) {
                    ImGui::TextDisabled("等首个 heartbeat");
                } else {
                    ImGui::TextUnformatted(row.endpoint.c_str());
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("%s（NAT 映射后的观测地址）", row.endpoint.c_str());
                    }
                }
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.family == 4 ? "v4" : row.family == 6 ? "v6" : "-");
                ImGui::TableNextColumn();
                if (row.connected) {
                    ImGui::TextUnformatted("已连接");
                } else {
                    ImGui::TextColored(semantic_warn(), "等首包");
                }
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(format_duration(row.age_s).c_str());
            }
        }
        ImGui::EndTable();
    }

    ImGui::EndChild();
    ImGui::PopStyleVar();
}

void draw_service_page(ServerUiState& s)
{
    // 页面整体可滚动：窗口被拖矮时不至于把最后一张表裁掉。
    ImGui::BeginChild("##service_scroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);

    // 三张卡之间的缝统一成 kCardGap。为什么不能只删掉那个 Dummy：两个 item 之间
    // ImGui 会各自补一个 ItemSpacing.y，参数卡与运行信息卡之间因为多了 Dummy(4)
    // 曾经是 18px，而运行信息卡与会话卡之间只有 7px——一宽一窄（用户 2026-11-06：
    // "运行信息和上面的输入框的间隔有点大"）。这里用一次反向位移把两张卡之间的
    // 距离**精确**定到 kCardGap，与 ItemSpacing.y 的实际取值无关（密度切换后依然成立）。
    constexpr float kCardGap = 7.0f;
    const float nudge = kCardGap - ImGui::GetStyle().ItemSpacing.y;

    draw_config_card(s);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + nudge);
    draw_runtime_card(s);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + nudge);
    draw_sessions(s);

    ImGui::EndChild();
}

// ---- 设置 → 统计（core 全量诊断；滚动由设置框的 tab 容器提供）----
// 字段覆盖 server_diagnostics_snapshot.h 的全部组：运行时/音频契约、会话与心跳、
// 采集、采集切换、分帧与环、分发、逐族网络、延迟账本。帧数只作为诊断原始量
// 出现；能换算的采集时间量以毫秒为主显示，会话每包帧数 F 本身不展示。
void draw_stats_tab(ServerUiState& s)
{
    const ServerSnapshot& snap = s.snapshot;
    const bool live = snap.diagnostics_live;
    const auto& d = snap.diag;
    const auto& r = snap.rates;
    // 采集侧帧 → ms 必须用设备格式；时间线跳帧 → ms 用会话格式。
    const std::uint32_t sample_rate = capture_rate_of(d);
    const std::uint32_t session_rate = d.audio_format.sample_rate != 0
        ? d.audio_format.sample_rate
        : sample_rate;

    const auto text = [live](std::string value) {
        return (live && !value.empty()) ? std::move(value) : std::string(kDash);
    };
    const auto tone = [live](bool condition, const ImVec4* color) {
        return (live && condition) ? color : nullptr;
    };
    const auto ull = [](auto value) { return static_cast<unsigned long long>(value); };

    // 帧 → 毫秒；采样率未知时回退到帧原文。只用于诊断展示，不参与任何决策。
    const auto frames_text = [sample_rate](std::uint64_t frames) {
        const std::string ms = ms_from_frames(frames, sample_rate);
        return ms.empty() ? fmt_text("%llu 帧", static_cast<unsigned long long>(frames))
                          : ms;
    };
    // 时间线/断流可能累积到几十秒；超过 1 秒改秒显示，避免"20478 ms"这种
    // 看着像故障的读数。
    const auto frames_span_text = [sample_rate](std::uint64_t frames) {
        if (sample_rate == 0) {
            return fmt_text("%llu 帧", static_cast<unsigned long long>(frames));
        }
        return format_span_ms(static_cast<double>(frames) * 1000.0
            / static_cast<double>(sample_rate));
    };
    const auto session_frames_span_text = [session_rate](std::uint64_t frames) {
        if (session_rate == 0) {
            return fmt_text("%llu 帧", static_cast<unsigned long long>(frames));
        }
        return format_span_ms(static_cast<double>(frames) * 1000.0
            / static_cast<double>(session_rate));
    };

    if (snap.phase == ServerPhase::Running && !snap.diagnostics_live) {
        if (!snap.diagnostics_error.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, semantic_error());
            ImGui::TextWrapped("诊断已停止：%s", snap.diagnostics_error.c_str());
            ImGui::PopStyleColor();
        } else {
            ImGui::TextDisabled("正在收集诊断数据…");
        }
        return; // 不把最后一拍冻结值继续当实时统计展示
    }
    ImGui::TextDisabled("每 500 ms 采一次；累计值自本次启动起算，速率是最近两次快照的差。");

    // ---- 运行时与音频契约 ----
    ImGui::SeparatorText("运行时与音频契约");
    if (begin_stat_table("##st_audio", 112.0f)) {
        stat_row(s, "运行时", text(std::string(runtime_state_text(d.state))));
        stat_row(s, "采集运行", text(bool_text(d.capture_running)));
        stat_row(s, "音频错误",
            text(std::string(audio_error_text(d.last_audio_error))),
            tone(d.last_audio_error != aqua::audio::AudioError::None, tone_error()));

        std::string format;
        if (d.audio_format.sample_rate > 0) {
            const bool opus = (d.codec == aqua::audio::MediaCodecKind::Opus);
            format = std::string(codec_text(d.codec)) + " / "
                + format_sample_rate(static_cast<int>(d.audio_format.sample_rate)) + " / "
                + format_channels(static_cast<int>(d.audio_format.channels)) + " / "
                + encoding_name_of(d.audio_format.encoding);
            if (!opus) {
                const std::uint32_t bytes_per_frame = d.audio_format.frame_bytes();
                if (bytes_per_frame > 0) {
                    format += fmt_text(" / %u kbps",
                        bytes_per_frame * d.audio_format.sample_rate * 8 / 1000);
                }
            }
        }
        stat_row(s, "会话格式", text(format));
        std::string capture_format;
        if (d.capture_format.sample_rate > 0) {
            capture_format = format_sample_rate(static_cast<int>(d.capture_format.sample_rate))
                + " / " + format_channels(static_cast<int>(d.capture_format.channels)) + " / "
                + encoding_name_of(d.capture_format.encoding);
        }
        stat_row(s, "采集格式", text(capture_format));
        const double packet_ms = packet_ms_of(d);
        stat_row(s, "每包时长", text(packet_ms > 0.0 ? format_ms(packet_ms) : std::string()));
        stat_row(s, "协商能力", text(fmt_text("PCM %s / Opus %s",
            d.allow_pcm_connection ? "开" : "关", d.allow_opus_connection ? "开" : "关")));
        if (!d.disabled_codec_detail.empty()) {
            stat_row(s, "能力限制", text(d.disabled_codec_detail),
                tone(true, tone_warn()));
        }
        ImGui::EndTable();
    }

    // ---- 会话与心跳 ----
    ImGui::SeparatorText("会话与心跳");
    if (begin_stat_table("##st_sess", 112.0f)) {
        stat_row(s, "存活会话", text(fmt_text("%zu 个", d.session.active)));
        stat_row(s, "累计建立", text(fmt_text("%llu 个（已连接 %llu）",
                                  ull(d.session.created), ull(d.session.connected))));
        stat_row(s, "续命 / 移除", text(fmt_text("%llu / %llu",
                                    ull(d.session.refreshed), ull(d.session.removed))));
        stat_row(s, "过期 / 清空", text(fmt_text("%llu / %llu",
                                    ull(d.session.expired), ull(d.session.removed_by_clear))));
        stat_row(s, "活跃年龄", text(d.session.activity_count > 0
                ? fmt_text("%zu 个 / 最新 %llu ms", d.session.activity_count,
                      ull(d.session.activity_newest_age_ms))
                : std::string()));
        const double timeout_ms = static_cast<double>(
            std::max<std::uint32_t>(1U, s.session_timeout_ms));
        stat_row(s, "最久未动", text(d.session.activity_count > 0
                ? fmt_text("%llu ms（超时 %.0f ms）",
                      ull(d.session.activity_oldest_age_ms), timeout_ms)
                : std::string(kDash)),
            tone(d.session.activity_count > 0
                    && static_cast<double>(d.session.activity_oldest_age_ms) >= timeout_ms * 0.8,
                tone_warn()));
        stat_row(s, "最老会话", text(d.session.session_age_ms > 0
                ? format_duration(static_cast<double>(d.session.session_age_ms) / 1000.0)
                : std::string(kDash)));
        stat_row(s, "心跳", text(fmt_text("%llu 收 / %llu 拒 / %s 每秒",
                              ull(d.net.heartbeat_received), ull(d.net.heartbeat_rejected),
                              format_rate(r.heartbeat_ps).c_str())));
        stat_row(s, "心跳 v4 / v6", text(fmt_text("%llu / %llu 收 / %llu / %llu 拒",
                                          ull(d.net.heartbeat_received_v4),
                                          ull(d.net.heartbeat_received_v6),
                                          ull(d.net.heartbeat_rejected_v4),
                                          ull(d.net.heartbeat_rejected_v6))));
        stat_row(s, "建立 / 续命 / ACK", text(fmt_text("%llu / %llu / %llu",
                                            ull(d.net.sessions_established),
                                            ull(d.net.sessions_refreshed),
                                            ull(d.net.heartbeat_ack_attempts))));
        stat_row(s, "报文分类", text(fmt_text("格式错误 %llu / 非心跳 %llu",
                                  ull(d.net.malformed_datagrams),
                                  ull(d.net.non_heartbeat_datagrams))));
        ImGui::EndTable();
    }

    // ---- 采集 ----
    ImGui::SeparatorText("采集");
    if (begin_stat_table("##st_cap", 112.0f)) {
        const bool quiescent = (d.capture.state == aqua::audio::AudioCaptureState::Quiescent)
            || (d.capture.current_quiescent_ms > 0);
        stat_row(s, "状态", text(fmt_text("%s / %s 帧/秒", capture_state_text(d.capture.state),
                              format_rate(r.capture_fps).c_str())),
            tone(quiescent, tone_error()));
        stat_row(s, "回调", text(fmt_text("%llu 次（静音 %llu）",
                              ull(d.capture.callbacks), ull(d.capture.silent_callbacks))));
        stat_row(s, "事件计数", text(fmt_text("事件 %llu / 查询 %llu / 空包 %llu / 就绪 %llu / 取缓冲 %llu",
                                  ull(d.capture.audio_events), ull(d.capture.packet_queries),
                                  ull(d.capture.packet_empty), ull(d.capture.packets_ready),
                                  ull(d.capture.get_buffer_success))));
        stat_row(s, "已采", text(fmt_text("%llu 帧 / %s", ull(d.capture.captured_frames),
                              format_bytes(d.capture.captured_bytes).c_str())));
        stat_row(s, "数据块", text(fmt_text("最近 %s / 最小 %s / 最大 %s",
                                frames_text(d.capture.packet_frames_last).c_str(),
                                (d.capture.packet_frames_min > 0
                                        ? frames_text(d.capture.packet_frames_min)
                                        : std::string("—")).c_str(),
                                (d.capture.packet_frames_max > 0
                                        ? frames_text(d.capture.packet_frames_max)
                                        : std::string("—")).c_str())));
        const std::string endpoint = ms_from_frames(d.capture.endpoint_buffer_frames, sample_rate);
        stat_row(s, "端点缓冲", text(endpoint.empty()
                ? fmt_text("%u 帧", d.capture.endpoint_buffer_frames)
                : fmt_text("%s（%u 帧）", endpoint.c_str(), d.capture.endpoint_buffer_frames)));
        stat_row(s, "断流", text(fmt_text("%llu 次 / 累计 %s（当前 %s / 最长 %s）",
                              ull(d.capture.quiescent_events),
                              format_span_ms(static_cast<double>(d.capture.quiescent_ms)).c_str(),
                              format_span_ms(static_cast<double>(d.capture.current_quiescent_ms))
                                  .c_str(),
                              format_span_ms(static_cast<double>(std::max(
                                  d.capture.current_quiescent_ms,
                                  d.capture.max_quiescent_ms))).c_str())),
            tone(quiescent, tone_warn()));
        stat_row(s, "时间线", text(fmt_text("恢复欠账 %s / 时间线缺口 %s / 跳过 %s",
                                frames_span_text(d.capture.last_resume_gap_frames).c_str(),
                                format_span_ms(d.capture.last_timeline_gap_ms).c_str(),
                                session_frames_span_text(d.capture.timeline_skipped_frames).c_str())));
        stat_row(s, "重采样丢弃",
            text(frames_span_text(d.capture.resample_dropped_frames)),
            tone(d.capture.resample_dropped_frames > 0, tone_warn()));
        stat_row(s, "事件归属", text(fmt_text("丢弃 %llu / 状态丢弃 %llu / 不连续 %llu / 位置无效 %llu",
                                  ull(d.capture.stale_events_dropped),
                                  ull(d.capture.stale_state_events_dropped),
                                  ull(d.capture.data_discontinuity_events),
                                  ull(d.capture.position_invalid_events))));
        stat_row(s, "时钟代次", text(fmt_text("%llu / %llu / 位置%s",
                                  ull(d.capture.stream_generation), ull(d.capture.position_epoch),
                                  d.capture.pos_valid ? "有效" : "未建立")));
        stat_row(s, "设备位置", text(fmt_text("%llu : %llu",
                                  ull(d.capture.first_device_position),
                                  ull(d.capture.last_device_position))));
        stat_row(s, "QPC", text(fmt_text("%llu : %llu ns", ull(d.capture.first_qpc_ns),
                              ull(d.capture.last_qpc_ns))));
        stat_row(s, "位置帧", text(fmt_text("%llu : %llu",
                                ull(d.capture.first_position_captured_frames),
                                ull(d.capture.last_position_captured_frames))));
        stat_row(s, "稳定时钟", text(fmt_text("%llu : %llu ns",
                                  ull(d.capture.first_position_steady_ns),
                                  ull(d.capture.last_position_steady_ns))));
        ImGui::EndTable();
    }

    // ---- 采集切换 ----
    ImGui::SeparatorText("采集切换");
    if (begin_stat_table("##st_switch", 112.0f)) {
        stat_row(s, "状态 / 结果", text(fmt_text("%s / %s",
                                      aqua::audio::capture_switch_state_name(
                                          d.capture_switch.state),
                                      aqua::audio::switch_outcome_name(
                                          d.capture_switch.last_outcome))));
        stat_row(s, "路由 / 来源", text(fmt_text("%s / %s",
                                      route_owner_text(d.capture_switch.route),
                                      capture_source_text(d.capture_switch.source))));
        stat_row(s, "实际设备",
            text(d.capture_switch.active_device_id.empty()
                    ? std::string(kDash)
                    : d.capture_switch.active_device_id));
        stat_row(s, "请求设备",
            text(d.capture_switch.requested_device_id.empty()
                    ? std::string("跟随系统")
                    : d.capture_switch.requested_device_id));
        stat_row(s, "最近切换", text(fmt_text("%s / %llu ms",
                                   audio_error_text(d.capture_switch.last_switch_error),
                                   ull(d.capture_switch.last_switch_duration_ms))),
            tone(d.capture_switch.last_switch_error != aqua::audio::AudioError::None,
                tone_warn()));
        ImGui::EndTable();
    }

    // ---- 分帧与环 ----
    ImGui::SeparatorText("分帧与环");
    if (begin_stat_table("##st_ring", 112.0f)) {
        stat_row(s, "分帧", text(fmt_text("输入 %llu 块 / %s / 输出 %llu 帧",
                              ull(d.packetizer.input_blocks),
                              format_bytes(d.packetizer.input_bytes).c_str(),
                              ull(d.packetizer.frames_emitted))));
        stat_row(s, "未对齐丢弃", text(fmt_text("%llu 块",
                                    ull(d.packetizer.rejected_unaligned_blocks))),
            tone(d.packetizer.rejected_unaligned_blocks > 0, tone_warn()));
        stat_row(s, "环积压", text(format_ms(d.ring.backlog_ms)));
        stat_row(s, "环写入 / 跳过", text(fmt_text("%llu / %llu 帧",
                                        ull(d.ring.written_frames), ull(d.ring.skipped_frames))),
            tone(d.ring.skipped_frames > 0, tone_warn()));
        ImGui::EndTable();
    }

    // ---- 分发（编码 + 广播）----
    ImGui::SeparatorText("分发");
    if (begin_stat_table("##st_disp", 112.0f)) {
        stat_row(s, "编码 / 广播", text(fmt_text("%llu 帧（%s/秒）/ 广播 %llu 帧（%s/秒）",
                                   ull(d.dispatcher.frames_encoded),
                                   format_rate(r.encoded_fps).c_str(),
                                   ull(d.dispatcher.frames_broadcast),
                                   format_rate(r.broadcast_fps).c_str())));
        stat_row(s, "无客户端", text(fmt_text("%llu 帧（%s/秒）",
                                ull(d.dispatcher.frames_without_clients),
                                format_rate(r.no_client_fps).c_str())));
        stat_row(s, "失败", text(fmt_text("编码 %llu / 分发 %llu / 交接丢弃 %llu",
                              ull(d.dispatcher.encode_failures),
                              ull(d.dispatcher.dispatch_failures),
                              ull(d.dispatcher.dropped_frames))),
            tone(d.dispatcher.encode_failures > 0 || d.dispatcher.dispatch_failures > 0
                    || d.dispatcher.dropped_frames > 0,
                tone_warn()));
        stat_row(s, "唤醒", text(fmt_text("发布 %llu / 唤醒 %llu",
                              ull(d.dispatcher.published_frames),
                              ull(d.dispatcher.worker_wakeups))));
        stat_row(s, "节拍", text(fmt_text("发送 %llu / 追赶补发 %llu 帧",
                              ull(d.dispatcher.paced_sends),
                              ull(d.dispatcher.catchup_drains))));
        stat_row(s, "追赶证据", text(fmt_text("晚醒 %llu 次 / 单次最多 %u 帧 / 丢拍 %llu",
                                  ull(d.dispatcher.catchup_bursts), d.dispatcher.max_burst,
                                  ull(d.dispatcher.phase_resets))),
            tone(d.dispatcher.phase_resets > 0, tone_warn()));
        stat_row(s, "块龄", text(fmt_text("均值 %s / P99 %s",
                              format_ms(d.dispatcher.block_age_ms).c_str(),
                              format_ms(d.dispatcher.block_age_p99_ms).c_str())));
        stat_row(s, "编码耗时", text(fmt_text("均值 %.1f / P99 %.1f / 最大 %.1f µs",
                                  d.dispatcher.encode_mean_us,
                                  d.dispatcher.encode_p99_us,
                                  d.dispatcher.encode_max_us)));
        ImGui::EndTable();
    }

    // ---- 网络：合计 + 逐族 ----
    ImGui::SeparatorText("数据面（合计）");
    if (begin_stat_table("##st_net_all", 96.0f)) {
        const auto total = d.net.transport.total();
        stat_row(s, "服务族", text(d.net.transport.served().to_string()));
        stat_row(s, "实际端口", text(snap.udp_port != 0
                ? fmt_text("%u", static_cast<unsigned>(snap.udp_port))
                : std::string()));
        stat_row(s, "收", text(fmt_text("%s 包/秒 / %s",
                              format_rate(r.rx_pps_v4 + r.rx_pps_v6).c_str(),
                              format_bytes(total.rx_bytes).c_str())));
        stat_row(s, "发", text(fmt_text("%s 包/秒 / %s",
                              format_rate(r.tx_pps_total()).c_str(),
                              format_bytes(total.tx_bytes).c_str())));
        stat_row(s, "错误", text(fmt_text("收 %llu / 发 %llu / 不可达 %llu",
                              ull(total.rx_errors), ull(total.tx_errors),
                              ull(total.rx_unreachable))),
            tone(total.rx_errors > 0 || total.tx_errors > 0, tone_warn()));
        stat_row(s, "丢弃", text(fmt_text("发送 %llu / 入队失败 %llu",
                              ull(total.tx_dropped), ull(total.tx_enqueue_failures))),
            tone(total.tx_dropped > 0, tone_warn()));
        stat_row(s, "发送队列", text(fmt_text("%zu 深度", total.tx_queue_depth)));
        stat_row(s, "接收退避", text(fmt_text("连续 %u 次 / 错误码 %d",
                                  total.rx_consecutive_errors,
                                  total.rx_last_error_code)),
            tone(total.rx_consecutive_errors > 0 || total.rx_last_error_code != 0,
                tone_warn()));
        ImGui::EndTable();
    }

    // 未服务的族照样出表（值全是 "-"），标题上标注"未服务"——不拿一句话顶替表体。
    const auto draw_family = [&s, &text, &tone, &ull, live](const char* title,
                                   const char* table_id,
                                   const aqua::net::UdpTransportStats& t, bool served,
                                   double rx_pps, double tx_pps) {
        ImGui::SeparatorText((live && !served)
                ? (std::string(title) + "（未服务）").c_str()
                : title);
        if (!begin_stat_table(table_id, 96.0f)) {
            return;
        }
        stat_row(s, "收", text(fmt_text("%s 包/秒 / %llu 包 / %s",
                              format_rate(rx_pps).c_str(), ull(t.rx_packets),
                              format_bytes(t.rx_bytes).c_str())));
        stat_row(s, "发", text(fmt_text("%s 包/秒 / %llu 包 / %s",
                              format_rate(tx_pps).c_str(), ull(t.tx_packets),
                              format_bytes(t.tx_bytes).c_str())));
        stat_row(s, "错误", text(fmt_text("收 %llu / 发 %llu / 不可达 %llu",
                              ull(t.rx_errors), ull(t.tx_errors), ull(t.rx_unreachable))),
            tone(t.rx_errors > 0 || t.tx_errors > 0, tone_warn()));
        stat_row(s, "丢弃", text(fmt_text("发送 %llu / 入队失败 %llu",
                              ull(t.tx_dropped), ull(t.tx_enqueue_failures))),
            tone(t.tx_dropped > 0, tone_warn()));
        stat_row(s, "发送队列", text(fmt_text("%zu 深度", t.tx_queue_depth)));
        stat_row(s, "接收退避", text(fmt_text("连续 %u 次 / 错误码 %d",
                                  t.rx_consecutive_errors, t.rx_last_error_code)),
            tone(t.rx_consecutive_errors > 0 || t.rx_last_error_code != 0, tone_warn()));
        ImGui::EndTable();
    };
    draw_family("数据面 IPv4", "##st_net4", d.net.transport.v4, d.net.transport.served_v4,
        r.rx_pps_v4, r.tx_pps_v4);
    draw_family("数据面 IPv6", "##st_net6", d.net.transport.v6, d.net.transport.served_v6,
        r.rx_pps_v6, r.tx_pps_v6);

    // ---- 延迟账本 ----
    ImGui::SeparatorText("延迟账本");
    if (begin_stat_table("##st_ledger", 112.0f)) {
        if (d.ledger.empty()) {
            stat_row(s, "账本", text(std::string()));
        } else {
            for (std::size_t i = 0; i < d.ledger.count(); ++i) {
                const auto& stage = d.ledger.stages()[i];
                std::string label = ledger_stage_text(stage.name);
                if (!stage.counted) {
                    label += "（参考）";
                }
                stat_row(s, label.c_str(),
                    text(stage.known ? format_ms(stage.ms) : std::string("未埋点")));
            }
            stat_row(s, "各段之和", text(format_ms(d.ledger.sum_ms())));
            stat_row(s, "总延迟", text(d.ledger.total_measured()
                    ? format_ms(d.ledger.total_ms())
                    : format_ms(d.ledger.sum_ms()) + "（无独立测量，等于各段之和）"));
            stat_row(s, "未归因", text(format_ms(d.ledger.unaccounted_ms())));
        }
        ImGui::EndTable();
    }
}

// ---- 设置 → 外观 ----
void draw_appearance_tab(ServerUiState& s)
{
    const auto text = [](UiStringId id) { return ui_text(id).data(); };
    ImGui::SeparatorText(text(UiStringId::ThemeSection));
    const Theme themes[] = { Theme::Dark, Theme::Light, Theme::Classic };
    for (int i = 0; i < 3; ++i) {
        if (i > 0) {
            ImGui::SameLine(0.0f, 24.0f);
        }
        if (ImGui::RadioButton(theme_name(themes[i]), s.theme == themes[i])) {
            s.theme = themes[i];
            apply_theme(s.theme, s.dpi_scale, s.density, s.rounding);
        }
    }

    ImGui::SeparatorText(text(UiStringId::InterfaceSection));
    const Density densities[] = { Density::Compact, Density::Normal, Density::Roomy };
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text(UiStringId::Density));
    ImGui::SameLine(0.0f, 20.0f);
    for (int i = 0; i < 3; ++i) {
        if (i > 0) {
            ImGui::SameLine(0.0f, 18.0f);
        }
        if (ImGui::RadioButton(density_name(densities[i]), s.density == densities[i])) {
            s.density = densities[i];
            apply_theme(s.theme, s.dpi_scale, s.density, s.rounding);
        }
        // tooltip 挂在**每一项**上：放在循环外时 IsItemHovered 只指最后一个
        // RadioButton，前两项悬停没有任何说明。
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", text(UiStringId::DensityTooltip));
        }
    }

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text(UiStringId::Rounding));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    int rounding = static_cast<int>(std::lround(s.rounding));
    if (ImGui::SliderInt("##rounding", &rounding, 0, 10,
            rounding == 0 ? text(UiStringId::SquareCorner) : "%d px")) {
        s.rounding = static_cast<float>(rounding);
        apply_theme(s.theme, s.dpi_scale, s.density, s.rounding);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", text(UiStringId::RoundingTooltipServer));
    }

    // 刷新率：main.cpp 的帧率节流直接读这个值（即时生效）。
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text(UiStringId::RefreshRate));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(220.0f);
    if (ImGui::BeginCombo("##frame_rate", kFrameRateModeNames[s.frame_rate_mode])) {
        for (int i = 0; i < kFrameRateModeCount; ++i) {
            const bool selected = (i == s.frame_rate_mode);
            if (ImGui::Selectable(kFrameRateModeNames[i], selected)) {
                s.frame_rate_mode = i;
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", text(UiStringId::RefreshRateTooltipServer));
    }
    // 实测帧率摆在右端：设置到底生效没有，一眼可见（不然只能凭"感觉顺不顺"）。
    {
        char fps_text[32];
        std::snprintf(fps_text, sizeof(fps_text), "当前 %d fps",
            static_cast<int>(s.render_fps + 0.5f));
        same_line_right(ImGui::CalcTextSize(fps_text).x);
        ImGui::TextDisabled("%s", fps_text);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("最近 0.5 秒的实际渲染帧率（含静止降频）。");
        }
    }

    ImGui::SeparatorText(text(UiStringId::FontSection));
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text(UiStringId::FontSize));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::SliderInt("##font_size", &s.font_size, 12, 24, "%d px");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", text(UiStringId::FontSizeTooltip));
    }
    ImGui::TextDisabled("%s", text(UiStringId::FontSizeRange));

    ImGui::SeparatorText("运行日志");
    // GUI 不提供 Trace（kGuiMinLogLevel）；下标 = 级别 - 下限。
    static const char* const kLevelNames[] = { "Debug", "Info", "Warn", "Error" };
    if (s.log.min_level < kGuiMinLogLevel) {
        s.log.min_level = kGuiMinLogLevel;
    }
    if (s.log.min_level > kLogError) {
        s.log.min_level = kLogError;
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("级别");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120.0f);
    if (ImGui::BeginCombo("##set_log_level", kLevelNames[s.log.min_level - kGuiMinLogLevel])) {
        for (int i = kGuiMinLogLevel; i <= kLogError; ++i) {
            const bool selected = (i == s.log.min_level);
            if (ImGui::Selectable(kLevelNames[i - kGuiMinLogLevel], selected)) {
                s.log.min_level = i;
                s.log_level_from_cli = false;
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("设置 core 的最低记录级别，同时过滤运行日志面板。\n"
                          "Debug 信息更多，但日志刷新和文件占用也更高。");
    }
    ImGui::SameLine(0.0f, 24.0f);
    ImGui::Checkbox("自动滚动", &s.log.autoscroll);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("跟随尾部：有新日志且正停在底部时自动滚到底；\n"
                          "手动上滚会暂停跟随，回到底部即恢复。");
    }

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("日志字号");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::SliderInt("##log_font_size", &s.log.font_size, 10, 20, "%d px");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("只作用于运行日志的输出框，与上面的 UI 字号相互独立。");
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("日志行数");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::SliderInt("##log_capacity", &s.log_capacity,
        kLogCapacityMin, kLogCapacityMax, "%d 行");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("运行日志最多保留多少行（环形缓冲，旧的自动挤出）。\n"
                          "日志量大时（例如 Debug 级别）建议 ≥ 5000，否则很快被冲掉。\n"
                          "Ctrl + 点击滑条可以直接输入数值。");
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("日志文件");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##log_file", "留空表示不写文件", s.log_file, sizeof(s.log_file));
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("与 CLI 的 --log-file 同义：启动时截断并持续写入这个文件。\n"
                          "路径改动于下次启动生效；留空表示只写控制台和运行日志面板。");
    }

    ImGui::SeparatorText("其他");
    if (ImGui::Button("恢复默认", ImVec2(120.0f, 0.0f))) {
        s.theme = Theme::Dark;
        s.density = Density::Normal;
        s.rounding = 5.0f;
        s.font_size = 16;
        s.log.min_level = kLogInfo;
        s.log_level_from_cli = false;
        s.log.autoscroll = true;
        s.log.font_size = 14;
        s.log_capacity = kLogCapacityDefault;
        s.log_file[0] = '\0';
        s.frame_rate_mode = 0;
        apply_theme(s.theme, s.dpi_scale, s.density, s.rounding);
        save_server_settings(s); // 重置也要落盘，否则下次启动又回到旧值
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("恢复外观与运行日志的默认值；不会修改服务参数或当前会话。");
    }
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("设置自动保存；失败原因会显示在设置窗口顶部。");
}

// ---- 设置 → 高级（默认编码 / 打包时长 / 音频格式 / 会话）----
void draw_advanced_tab(ServerUiState& s)
{
    const ServerPhase phase = s.snapshot.phase;
    const bool busy = (phase == ServerPhase::Starting || phase == ServerPhase::Stopping);
    const bool editable = (phase != ServerPhase::Running) && !busy;

    ImGui::TextDisabled("改动于下次「启动服务」时生效%s。",
        editable ? "" : "；本次运行中不可修改");

    ImGui::BeginDisabled(!editable);

    // ---- 默认编码 ----
    ImGui::SeparatorText("默认编码");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("默认编码");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##adv_codec",
            kCodecNames[std::clamp(s.codec_index, 0, kCodecCount - 1)])) {
        for (int i = 0; i < kCodecCount; ++i) {
            if (ImGui::Selectable(kCodecNames[i], s.codec_index == i)) {
                s.codec_index = i;
                // 默认编码必须被允许；切过去时顺手把它打开，而不是留一个
                // "选中了一个被禁止的 codec" 的非法组合。
                if (i == 1) {
                    s.allow_opus = true;
                } else {
                    s.allow_pcm = true;
                }
                normalize_form_for_codec(s, false);
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("服务端自己的流、以及客户端没有指定编码器时的默认下发配置。\n"
                          "客户端仍可在允许范围内协商另一种编码。");
    }
    ImGui::TextDisabled("客户端没有指定编码器时的默认下发配置");

    // 允许客户端协商的编码：默认编码那一项锁成勾选（core 也要求它必须被允许）。
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("允许客户端使用");
    ImGui::SameLine();
    for (int i = 0; i < kCodecCount; ++i) {
        if (i > 0) {
            ImGui::SameLine();
        }
        const bool is_default = (s.codec_index == i);
        bool& allow = (i == 1) ? s.allow_opus : s.allow_pcm;
        const char* label = (i == 1) ? "Opus" : "PCM";
        ImGui::BeginDisabled(is_default);
        if (ImGui::Checkbox(label, &allow) && !is_default) {
            // 至少保留一个；另一项被关掉时不能把默认编码这一项也关掉。
            if (!s.allow_pcm && !s.allow_opus) {
                allow = true;
            }
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            if (is_default) {
                ImGui::SetTooltip("默认编码必须被允许；想关掉它请先把默认编码切成另一个。");
            } else {
                ImGui::SetTooltip("允许客户端在连接时协商这个编码。\n"
                                  "关掉后只能使用默认编码。");
            }
        }
    }
    ImGui::TextDisabled("关掉某个编码后，客户端只能协商仍在列表里的编码；连接时会被明确拒绝。");

    // ---- 默认打包时长 ----
    ImGui::SeparatorText("默认打包时长");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("PCM 每包");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140.0f);
    ImGui::InputDouble("##adv_pcm_packet_ms", &s.default_pcm_packet_ms, 0.5, 1.0, "%.2f");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("默认编码为 PCM 的会话使用这个时长；\n"
                          "只请求 PCM、没有指定时长的客户端也用它。");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("ms（0 < ms ≤ 100）");

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Opus 每包");
    ImGui::SameLine();
    char opus_label[32];
    std::snprintf(opus_label, sizeof(opus_label), "%.1f ms", s.default_opus_packet_ms);
    ImGui::SetNextItemWidth(140.0f);
    if (ImGui::BeginCombo("##adv_opus_packet_ms", opus_label)) {
        for (int i = 0; i < kOpusPacketMsCount; ++i) {
            char item[32];
            std::snprintf(item, sizeof(item), "%.1f ms", kOpusPacketMsMenu[i]);
            const bool selected
                = std::fabs(s.default_opus_packet_ms - kOpusPacketMsMenu[i]) < 1e-9;
            if (ImGui::Selectable(item, selected)) {
                s.default_opus_packet_ms = kOpusPacketMsMenu[i];
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("默认编码为 Opus 的会话使用这个时长；\n"
                          "只请求 Opus、没有指定时长的客户端也用它。");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("ms（仅 2.5 / 5 / 10 / 20）");
    ImGui::TextDisabled("实际包时长由 core 按会话采样率取整，启动后在「运行信息」里显示。");

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("默认 Opus 码率");
    ImGui::SameLine();
    char kbps_label[32];
    std::snprintf(kbps_label, sizeof(kbps_label), "%u kbps", s.default_opus_kbps);
    ImGui::SetNextItemWidth(140.0f);
    if (ImGui::BeginCombo("##adv_opus_kbps", kbps_label)) {
        for (int i = 0; i < kOpusBitrateCount; ++i) {
            char item[32];
            std::snprintf(item, sizeof(item), "%u kbps", kOpusBitrateMenu[i]);
            const bool selected = s.default_opus_kbps == kOpusBitrateMenu[i];
            if (ImGui::Selectable(item, selected)) {
                s.default_opus_kbps = kOpusBitrateMenu[i];
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("客户端请求 Opus 但没有指定码率时，服务端下发这个值；\n"
                          "客户端显式请求时以请求值为准。");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("kbps（客户端未指定时使用）");

    // ---- 音频格式 ----
    ImGui::SeparatorText("音频格式");
    if (ImGui::Checkbox("使用采集设备的默认格式", &s.follow_format)) {
        // 从"跟随设备"切到显式格式时，把上次留着的字段拉回当前默认编码的
        // 合法组合（Opus → 1–2 声道 / s16|f32；采样率由 core 做会话 SRC）。
        if (!s.follow_format) {
            normalize_form_for_codec(s, false);
        }
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("推荐。采集设备保持自身默认格式；启动后，会话格式显示在\n"
                          "「服务」页的「会话格式」行，采集设备格式见 设置 → 统计。");
    }
    if (s.follow_format) {
        ImGui::TextDisabled("格式由采集设备决定；Opus 会话会自动重采样到 48 kHz。");
    } else {
        if (ImGui::BeginTable("##adv_fmt", 2, ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed, 84.0f);
            ImGui::TableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch, 1.0f);

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("采样率");
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputInt("##adv_rate", &s.sample_rate, 100, 1000);
            s.sample_rate = std::clamp(s.sample_rate, 1, 768000);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("显式采集格式的采样率；设备不支持时启动会失败。\n"
                                  "Opus 会话会由采集侧自动重采样到 48 kHz。");
            }

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("声道");
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputInt("##adv_ch", &s.channels, 0, 0);
            s.channels = std::clamp(s.channels, 1, s.codec_index == 1 ? 2 : 64);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("显式采集格式的声道数；PCM 支持 1–64，Opus 支持 1–2。\n"
                                  "设备不支持时启动会失败。");
            }

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("编码");
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##adv_enc",
                    kEncodings[std::clamp(s.encoding_index, 0, kEncodingCount - 1)].name)) {
                for (int i = 0; i < kEncodingCount; ++i) {
                    // Opus 编码器只接受 s16/f32（s32/s24/u8 会直接建不出编码器），
                    // 所以收窄可选项而不是禁用整行——采集格式仍然可以自己选。
                    const bool allowed = (s.codec_index != 1)
                        || kEncodings[i].encoding == aqua::audio::AudioEncoding::PCM_S16LE
                        || kEncodings[i].encoding == aqua::audio::AudioEncoding::PCM_F32LE;
                    ImGui::BeginDisabled(!allowed);
                    if (ImGui::Selectable(kEncodings[i].name, s.encoding_index == i) && allowed) {
                        s.encoding_index = i;
                    }
                    ImGui::EndDisabled();
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("显式采集格式的样本编码；Opus 只接受 PCM S16LE / F32LE。\n"
                                  "设备不支持时启动会失败，不会静默换格式。");
            }
            ImGui::EndTable();
        }
        if (s.codec_index == 1) {
            ImGui::TextDisabled("Opus 会话固定 48 kHz、1–2 声道、PCM S16LE/F32LE；\n"
                                "设备采样率不同时，采集侧会自动重采样（SRC）到 48 kHz。");
        } else {
            ImGui::TextDisabled("设备不支持该格式时启动会失败（不会静默改成别的格式）。");
        }
    }

    // ---- 会话 ----
    ImGui::SeparatorText("会话");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("会话超时");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140.0f);
    const std::uint32_t timeout_step = 500;
    const std::uint32_t timeout_step_fast = 1000;
    ImGui::InputScalar("##session_timeout_ms", ImGuiDataType_U32, &s.session_timeout_ms,
        &timeout_step, &timeout_step_fast, "%u");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("客户端多久没有控制面 Keepalive 就判为掉线。\n"
                          "应明显大于客户端 1s 的 Keepalive 间隔。");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("ms");

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("清理扫描");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140.0f);
    const std::uint32_t reap_step = 50;
    const std::uint32_t reap_step_fast = 100;
    ImGui::InputScalar("##session_reap_interval_ms", ImGuiDataType_U32,
        &s.session_reap_interval_ms, &reap_step, &reap_step_fast, "%u");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("多久扫描一次超时会话。只影响清理的及时性，不影响音频路径。\n"
                          "建议不大于「会话超时」，否则死会话会多留一段时间。");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("ms");
    ImGui::TextDisabled("超时默认 5000 ms、清理扫描默认 200 ms；只影响会话回收速度。");

    ImGui::EndDisabled();

    if (!editable) {
        ImGui::Separator();
        ImGui::TextDisabled("运行中不可修改：这些是启动时固化进 ServerRuntime 的参数。");
    }
}

// ---- 设置窗口（模态：外观 / 统计 / 高级）----
// 与 client 的设置框同一套：居中、固定尺寸可拖大、Esc 关闭、每个 tab 自带滚动。
void draw_settings_window(ServerUiState& s)
{
    if (!s.show_settings) {
        return;
    }
    ImGui::OpenPopup(kSettingsTitle);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing,
        ImVec2(0.5f, 0.5f));
    // 首帧尺寸必须给：hidden 帧窗口是初始窄宽，靠 AutoResize 反推会把高度炸开。
    const ImVec2 work = ImGui::GetMainViewport()->WorkSize;
    const float max_h = std::max(320.0f, work.y - 40.0f);
    // 600×680：统计页现在覆盖 core 的全部诊断组，560 高只能看到最上面两组；
    // 首屏给足高度，内容仍可滚动，窗口也可拖大。
    ImGui::SetNextWindowSize(ImVec2(600.0f, std::min(680.0f, max_h)), ImGuiCond_Appearing);
    ImGui::SetNextWindowSizeConstraints(ImVec2(480.0f, 320.0f), ImVec2(920.0f, max_h));
    if (ImGui::BeginPopupModal(kSettingsTitle, &s.show_settings, ImGuiWindowFlags_NoCollapse)) {
        if (!s.settings_error.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, semantic_error());
            ImGui::TextWrapped("%s", s.settings_error.c_str());
            ImGui::PopStyleColor();
            ImGui::Separator();
        }
        // Esc 关窗：正在文本框里打字时不抢 Esc——那一下应该先退出编辑。
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::GetIO().WantTextInput) {
            s.show_settings = false;
            ImGui::CloseCurrentPopup();
        }

        const bool want_appearance = (s.settings_tab == kSettingsAppearance);
        const bool want_stats = (s.settings_tab == kSettingsStats);
        const bool want_advanced = (s.settings_tab == kSettingsAdvanced);

        struct TabSpec {
            const char* label;
            const char* child_id;
            bool wanted;
            void (*draw)(ServerUiState&);
        };
        const TabSpec tabs[] = {
            { "外观", "##tab_appearance", want_appearance, &draw_appearance_tab },
            { "统计", "##tab_stats", want_stats, &draw_stats_tab },
            { "高级", "##tab_advanced", want_advanced, &draw_advanced_tab },
        };
        if (ImGui::BeginTabBar("##settings_tabs")) {
            for (const TabSpec& tab : tabs) {
                if (ImGui::BeginTabItem(tab.label, nullptr,
                        tab.wanted ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None)) {
                    if (tab.wanted) {
                        s.settings_tab = -1; // 请求已兑现
                    }
                    // 内容区填满 tab 以下的剩余高度：内容超高时自己滚动。
                    ImGui::BeginChild(tab.child_id, ImVec2(0.0f, 0.0f));
                    tab.draw(s);
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }
            }
            ImGui::EndTabBar();
        }

        // EndPopup 必须在 if 内：BeginPopupModal 返回 false 时内部已自行 EndPopup。
        ImGui::EndPopup();
    }
}

void draw_log_page(ServerUiState& s)
{
    draw_log_panel(s.log);
}

void draw_page_tabs(ServerUiState& s)
{
    const int request = s.page_request;
    s.page_request = -1;

    if (ImGui::BeginTabBar("##srv_pages")) {
        const ImGuiTabItemFlags service_flags = (request == kPageService)
            ? ImGuiTabItemFlags_SetSelected
            : 0;
        const ImGuiTabItemFlags log_flags = (request == kPageLog)
            ? ImGuiTabItemFlags_SetSelected
            : 0;
        if (ImGui::BeginTabItem("服务", nullptr, service_flags)) {
            draw_service_page(s);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("运行日志", nullptr, log_flags)) {
            draw_log_page(s);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
}

// ---- 状态栏：阶段 / 控制端点 / 数据面实际绑定 / 运行时长 ----
// 顶部不再重复这些信息，所以这里要写全：控制面与数据面本来就分别绑定，
// "数据面到底绑在哪个地址上"是客户端连不上时的第一问（通配地址 vs 具体网卡、
// 端口是不是被系统改成了临时端口）。逐族服务与否收进 tooltip：v4+v6 这种缩写
// 放在常驻行里既占地方又看不出是哪几族。
void draw_status_bar(const ServerUiState& s)
{
    const ServerSnapshot& snap = s.snapshot;
    const bool live = (snap.phase == ServerPhase::Running);

    // 右段两件，从右到左：运行时长（贴右缘）、客户端数（在它左边）。
    // 客户端数为什么值得放状态栏：它只出现在「服务」页的会话卡里，切到「运行日志」
    // 页就完全看不见了——而"现在到底有没有人在听"是服务端最常瞄一眼的信息。
    // 服务端没有"唯一的会话号"（多客户端时每个会话一个），所以这里用数量。
    const ImGuiStyle& st = ImGui::GetStyle();
    const float gap = st.ItemSpacing.x * 2.0f;
    std::string right;
    std::string clients;
    if (live && snap.diagnostics_live) {
        right = format_duration(snap.uptime_s);
        clients = fmt_text("%zu 个客户端", snap.sessions.size());
    }
    const float dur_w = right.empty() ? 0.0f : ImGui::CalcTextSize(right.c_str()).x;
    const float clients_w = clients.empty()
        ? 0.0f
        : ImGui::CalcTextSize(clients.c_str()).x + gap; // 含与时长之间的间隔
    const float right_total = dur_w + clients_w;

    // 左段按信息量从多到少排好候选，放不下就降级（与 client 的状态栏同一策略）：
    // 窄窗口时先丢数据面绑定，再丢控制端点——"服务在不在跑"永远看得见，
    // 完整绑定信息仍然悬停可得（tooltip 一直带 status_detail + 服务族）。
    std::string full = server_phase_label(snap.phase);
    if (!snap.control_endpoint.empty()) {
        full += " / 控制 " + snap.control_endpoint;
    }
    std::string full_data = full;
    if (live && !snap.udp_bind.empty()) {
        full_data += " / 数据 " + snap.udp_bind;
    }

    const float dot_w = ImGui::CalcTextSize("● ").x;
    const float avail = ImGui::GetContentRegionMax().x - ImGui::GetCursorPosX()
        - right_total - gap;

    std::string left;
    if (ImGui::CalcTextSize(full_data.c_str()).x <= avail - dot_w) {
        left = full_data;
    } else if (ImGui::CalcTextSize(full.c_str()).x <= avail - dot_w) {
        left = full;
    } else {
        left = server_phase_label(snap.phase);
    }

    ImGui::TextColored(phase_color(snap.phase), "● %s", left.c_str());
    std::string tip = snap.status_detail;
    if (live && !snap.served_families.empty()) {
        if (!tip.empty()) {
            tip += "\n";
        }
        tip += "数据面服务族：" + snap.served_families;
    }
    if (live && !snap.diagnostics_live && !snap.diagnostics_error.empty()) {
        if (!tip.empty()) {
            tip += "\n";
        }
        tip += snap.diagnostics_error;
    }
    if (!tip.empty() && ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", tip.c_str());
    }
    if (!clients.empty()) {
        same_line_right(right_total);
        ImGui::TextDisabled("%s", clients.c_str());
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("本次运行中存活的客户端数（= 「服务」页会话卡里的行数）：\n"
                              "Created 等首包 + 已 Connected。");
        }
    }
    if (!right.empty()) {
        same_line_right(dur_w);
        ImGui::TextDisabled("%s", right.c_str());
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("本次运行时长（从服务启动成功算起）");
        }
    }
}

void draw_menu_bar(ServerUiState& s)
{
    if (!ImGui::BeginMainMenuBar()) {
        return;
    }
    if (ImGui::BeginMenu("文件")) {
        const ServerPhase phase = s.snapshot.phase;
        const bool running = (phase == ServerPhase::Running || phase == ServerPhase::Starting);
        const bool busy = (phase == ServerPhase::Starting || phase == ServerPhase::Stopping);
        if (ImGui::MenuItem(running ? "停止服务" : "启动服务", nullptr, false, !busy)) {
            toggle_server(s);
        }
        ImGui::Separator();
        if (ImGui::MenuItem("退出")) {
            s.quit_requested = true;
        }
        ImGui::EndMenu();
    }
    // 三个入口都打开同一个设置框，只是落在不同 tab（与 client 完全一致的路径）。
    if (ImGui::BeginMenu("设置")) {
        if (ImGui::MenuItem("外观设置…")) {
            s.settings_tab = kSettingsAppearance;
            s.show_settings = true;
        }
        if (ImGui::MenuItem("统计…")) {
            s.settings_tab = kSettingsStats;
            s.show_settings = true;
        }
        if (ImGui::MenuItem("高级设置…")) {
            s.settings_tab = kSettingsAdvanced;
            s.show_settings = true;
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("帮助")) {
        if (ImGui::MenuItem("关于 Aqua Server")) {
            s.show_about = true;
        }
        ImGui::EndMenu();
    }
    ImGui::EndMainMenuBar();
}

void draw_about_window(ServerUiState& s)
{
    if (!s.show_about) {
        return;
    }
    ImGui::OpenPopup("关于 Aqua Server");
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing,
        ImVec2(0.5f, 0.5f));
    // 与 client 的关于窗同一个坑：AlwaysAutoResize + TextWrapped 的首帧宽度很窄，
    // 高度会炸到接近视口高。给一个合理首帧宽度即可。
    ImGui::SetNextWindowSize(ImVec2(460.0f, 0.0f), ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("关于 Aqua Server", &s.show_about,
            ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse
                | ImGuiWindowFlags_AlwaysAutoResize)) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            s.show_about = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::Text("Aqua Server");
        ImGui::TextDisabled("v%s（%s）", AQUA_SERVER_CLI_VERSION, AQUA_GIT_HASH);
        ImGui::TextDisabled("音频流共享服务端");
        ImGui::Dummy(ImVec2(0.0f, 6.0f));

        // 与 client 的关于窗同一份清单、同一种排法（两列等宽、只列组件名）：
        // 两端是同一个仓库的产物，用的库本来就该一样。
        ImGui::SeparatorText("开源组件");
        struct Credit {
            const char* name;
            const char* url;
        };
        const Credit credits[] = {
            { "Dear ImGui", "https://github.com/ocornut/imgui" },
            { "SDL3", "https://github.com/libsdl-org/SDL" },
            { "spdlog", "https://github.com/gabime/spdlog" },
            { "Asio", "https://github.com/chriskohlhoff/asio" },
            { "vcpkg", "https://github.com/microsoft/vcpkg" },
        };
        constexpr int kCreditCount = static_cast<int>(sizeof(credits) / sizeof(credits[0]));
        if (ImGui::BeginTable("##credits", 2, ImGuiTableFlags_SizingStretchSame)) {
            for (int i = 0; i < kCreditCount; i += 2) {
                ImGui::TableNextRow();
                for (int c = 0; c < 2; ++c) {
                    ImGui::TableNextColumn();
                    const int idx = i + c;
                    if (idx < kCreditCount) {
                        ImGui::TextLinkOpenURL(credits[idx].name, credits[idx].url);
                    }
                }
            }
            ImGui::EndTable();
        }

        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        ImGui::SeparatorText("项目");
        ImGui::TextLinkOpenURL("GitHub", "https://github.com/aquawius/aqua");
        ImGui::SameLine();
        ImGui::TextLinkOpenURL("问题反馈", "https://github.com/aquawius/aqua/issues");
        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        ImGui::TextWrapped("安全提示：Aqua 的 UDP 心跳没有认证，音频也未加密；"
                           "请勿将服务端直接暴露到公网。");
        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        if (ImGui::Button("关闭", ImVec2(-FLT_MIN, 0.0f))) {
            s.show_about = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

} // namespace

// 表单 → ServerRuntimeConfig。失败时写 s.form_error 并返回 false。
// 只拦"一眼能看出错"的东西：端口越界、IP 不是字面量、一个族都没开；更深层的
// 校验交给 ServerRuntime（启动失败的原因会显示在状态行 / 运行日志里）。
//
// 载入表单后、以及切换默认编码时都走同一个归一化，避免两处规则漂移。
// GUI 不接受 F：这里只保证"Opus + 显式格式"是核心能表达的合法组合。显式
// 命令行格式不静默改写（build_config_from_form 会给出可操作的错误），存档/界面
// 里上次留下的旧值则修正到 Opus 的硬约束。
void normalize_form_for_codec(ServerUiState& s, bool format_explicit)
{
    if (s.codec_index == 1) {
        s.allow_opus = true;
        if (!s.follow_format && !format_explicit) {
            s.channels = std::clamp(s.channels, 1, 2);
            const auto encoding
                = kEncodings[std::clamp(s.encoding_index, 0, kEncodingCount - 1)].encoding;
            if (encoding != aqua::audio::AudioEncoding::PCM_S16LE
                && encoding != aqua::audio::AudioEncoding::PCM_F32LE) {
                s.encoding_index = 2; // PCM F32LE
            }
        }
    } else {
        s.allow_pcm = true;
    }
    if (!s.allow_pcm && !s.allow_opus) {
        s.allow_pcm = true;
        s.allow_opus = true;
    }
}

const char* server_phase_label(ServerPhase phase)
{
    switch (phase) {
    case ServerPhase::Starting: return "启动中…";
    case ServerPhase::Running:  return "运行中";
    case ServerPhase::Stopping: return "正在停止…";
    case ServerPhase::Failed:   return "异常停止";
    case ServerPhase::Idle:
    default:                    return "已停止";
    }
}

void load_form_from_config(ServerUiState& s, const aqua::runtime::ServerRuntimeConfig& config)
{
    std::snprintf(s.tcp_port, sizeof(s.tcp_port), "%u", static_cast<unsigned>(config.tcp_port));

    // CLI 的 "none" 在配置里就是空串：空 = 该族关闭。界面用勾选框表达，
    // 地址框保留一个可编辑的默认值（重新勾选时不用重新输入）。
    s.ipv4_enabled = !config.ipv4.empty();
    s.ipv6_enabled = !config.ipv6.empty();
    std::snprintf(s.ipv4, sizeof(s.ipv4), "%s",
        s.ipv4_enabled ? config.ipv4.c_str() : "0.0.0.0");
    std::snprintf(s.ipv6, sizeof(s.ipv6), "%s",
        s.ipv6_enabled ? config.ipv6.c_str() : "::");
    std::snprintf(s.udp_port, sizeof(s.udp_port), "%u", static_cast<unsigned>(config.udp_port));

    s.follow_format = !config.format.has_value();
    if (config.format.has_value()) {
        s.sample_rate = static_cast<int>(config.format->sample_rate);
        s.channels = static_cast<int>(config.format->channels);
        s.encoding_index = encoding_index_of(config.format->encoding);
    }
    s.codec_index = (config.default_codec == aqua::audio::MediaCodecKind::Opus) ? 1 : 0;
    s.allow_pcm = config.allow_pcm_connection;
    s.allow_opus = config.allow_opus_connection;
    s.default_pcm_packet_ms = config.default_pcm_packet_duration_ms;
    s.default_opus_packet_ms = config.default_opus_packet_duration_ms;
    s.default_opus_kbps = config.default_opus_bitrate_kbps;
    s.session_timeout_ms = static_cast<std::uint32_t>(std::clamp<std::int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(config.session_timeout).count(),
        1, static_cast<std::int64_t>(UINT32_MAX)));
    s.session_reap_interval_ms = static_cast<std::uint32_t>(std::clamp<std::int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            config.session_reap_interval).count(),
        1, static_cast<std::int64_t>(UINT32_MAX)));
    s.capture_source = (config.capture.source == aqua::audio::AudioCaptureSource::INPUT_DEVICE) ? 1 : 0;

    const auto& route = config.capture.route;
    if (route.is_pinned() && route.device.has_value()) {
        s.pin_device = true;
        s.pinned_device_id = route.device->value();
    }
}

void poll_capture_devices(ServerUiState& s)
{
    const ServerPhase phase = s.snapshot.phase;
    if (phase == ServerPhase::Running || phase == ServerPhase::Starting
        || phase == ServerPhase::Stopping) {
        return; // 表单禁用期间不枚举（省掉系统调用的抖动）
    }
    DeviceCache& cache = device_cache();
    const double now = ImGui::GetTime();
    if (cache.source == s.capture_source && now - cache.last_refresh < 3.0) {
        return;
    }
    cache.source = s.capture_source;
    cache.last_refresh = now;
    const auto direction = (s.capture_source == 1)
        ? aqua::audio::AudioDeviceDirection::INPUT
        : aqua::audio::AudioDeviceDirection::OUTPUT;
    const bool refreshed = refresh_capture_device_snapshot(s, [&]()
        -> std::optional<std::vector<aqua::audio::AudioDevice>> {
        if (cache.manager == nullptr) {
            cache.manager = aqua::audio::create_device_manager();
        }
        if (cache.manager == nullptr) {
            return std::nullopt;
        }
        return cache.manager->enumerate(direction);
    });
    if (!refreshed && now - cache.last_error_log_at >= 5.0) {
        cache.last_error_log_at = now;
        log_buffer().append(kLogWarn,
            std::string("audio device enumeration failed; keeping last snapshot: ")
            + s.enumeration_error);
    }
}

void toggle_server(ServerUiState& s)
{
    const ServerPhase phase = s.snapshot.phase;
    if (phase == ServerPhase::Stopping) {
        return; // 收尾中：连点没有意义
    }
    if (phase == ServerPhase::Running || phase == ServerPhase::Starting) {
        s.form_error.clear();
        ServerSession::instance().stop();
        aqua::log_info("event=gui.stop_requested");
        return;
    }

    // 启动后表单锁定、不再枚举设备，但「当前捕获」还要显示名字：趁现在
    // （Idle）刷一次列表，否则运行中只能显示 WASAPI endpoint id。
    poll_capture_devices(s);

    aqua::runtime::ServerRuntimeConfig config;
    if (!build_config_from_form(s, config)) {
        return; // form_error 已由 build 写好
    }
    s.form_error.clear();
    s.config = config; // 记住本次实际使用的配置（重启沿用；会话超时读数也用它）
    if (!ServerSession::instance().start(config)) {
        s.form_error = "上一轮服务仍在收尾，请稍后再试";
        return;
    }
    aqua::log_info("event=gui.start_requested");
}

void draw_server_window(ServerUiState& s)
{
    poll_capture_devices(s);

    draw_menu_bar(s);
    setup_main_window_rect();

    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize
        | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar
        | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus;
    // 菜单栏与主窗口之间不留空行（WindowPadding.y 压 0；内容区自己补一个标准间距）。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
        ImVec2(ImGui::GetStyle().WindowPadding.x, 0.0f));
    ImGui::Begin("##aqua_server_main", nullptr, flags);
    ImGui::PopStyleVar();

    // 状态栏预留：分隔线 + 一行文字 + **底部呼吸位**。按 client 同一公式预留
    // （一个 FrameHeight + 一行行高）：实际文字用不掉这么多，剩下的就是文字与
    // 窗口底缘之间的空隙——曾经按"精确 32px"预留，结果状态栏文字贴死底边
    // （用户 2026-11-06 反馈"太靠下了，没有间隔"），宁多勿少。
    const float status_h = ImGui::GetFrameHeight() + ImGui::GetTextLineHeightWithSpacing();
    ImGui::BeginChild("##content", ImVec2(0.0f, -status_h), ImGuiChildFlags_None);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + ImGui::GetStyle().WindowPadding.y);
    draw_page_tabs(s);
    ImGui::EndChild();

    ImGui::Separator();
    draw_status_bar(s);
    ImGui::End();

    draw_settings_window(s);
    draw_about_window(s);
}

} // namespace aqua::gui
