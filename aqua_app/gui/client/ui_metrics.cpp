#include "ui_panels.h"

#include "ui_demo.h"
#include "ui_state.h"

#include <aqua/audio/audio_format.h>
#include <aqua/audio/playback/audio_playback.h>
#include <aqua/audio/playback/playback_state.h>
#include <aqua/audio/playback/playout/playout_policy.h>
#include <aqua/audio/playback/playout/playout_types.h>
#include <aqua/audio/playback/playout/rate_actuator.h>
#include <aqua/audio/playback/playout/source_clock_tracker.h>
#include <aqua/config/network_config.h>

#include <imgui.h>


#include <algorithm>
#include <cfloat>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace aqua::gui {
namespace {

// 等宽字号 = UI 基准字号 × 0.875（16 → 14，与早期手工调校值一致）。
// 注意 PushFont 接收的是"未缩放"基准值：style.FontScaleDpi 会统一再乘，
// 所以这里直接用 UiState.appearance.font_size 推导，不掺 DPI。

// 全部指标的单一口径表：按 MetricId 的顺序排列（缓冲组 6 + 链路组 6）。
// 面板卡片、设置→统计的详表、tooltip 都从这里取，改口径只改这一处。
struct MetricSpec {
    const char* label;
    const char* desc;
};

constexpr MetricSpec kMetricSpecs[kMetricIdCount] = {
    { "缓冲水位", "lead p50 / 当前 target（1.0 表示 正好压在目标上；用 p50 不跟瞬时抖动）" },
    { "占用", "lead p50 / target（槽）；「缓冲水位」百分比就是同一比值的百分比形式" },
    { "领先", "音频领先播放头的毫秒数（lead_ms；槽数在统计页）" },
    { "目标", "当前 target（自适应驱动，或固定模式的钉住值），毫秒" },
    { "欠载", "播放头拿不到真实音频的比例（missing frames / pull frames）" },
    { "重锚/掩盖", "恢复事件（重锚/DropToTarget/Resync）/ 被 PLC 或 fill 顶替的槽数；非零不直接等同于可听中断" },
    { "网络抖动", "到达抖动的平滑估计（RFC 3550 interarrival，只观测不驱动水位）" },
    { "缺口率", "接收序列缺口率（乱序与丢包都计入，不叫丢包率）" },
    { "到达速率", "UDP 收包速率（含音频与 ACK 等；两次快照差值 / 实际间隔，平滑后）" },
    { "接收量", "本次会话累计收到的 UDP 字节（音频 + ACK 等）" },
    { "发送量", "本次会话累计发送的心跳字节" },
    { "乱序/迟到", "乱序到达的包 / 到达太晚已被跳过的包（迟到会直接造成掩盖）" },
    { "心跳", "链路存活：心跳 ACK 正常 / 连续未回应的次数。原始毫秒数在设置→统计" },
    { "播放", "本机播放是否在跑（PlaybackManager 状态）。连接正常但播放停了就听不到声音" },
};

// 口径表下标越界保护：enum 与表必须一一对应，编译期已由数组长度保证；
// 这里只把 id 转下标。
constexpr int metric_index(MetricId id)
{
    return static_cast<int>(id);
}

// 健康色阈值（水位与欠载共用；曲线也用它）。
ImVec4 underrun_color(double ratio)
{
    if (ratio > 0.05) {
        return semantic_error();
    }
    if (ratio > 0.02) {
        return semantic_warn();
    }
    return ImGui::GetStyleColorVec4(ImGuiCol_Text);
}

// 演示模式下 14 个指标的拟真值（水面数据 + 链路数据两套公式拼起来）。
struct DemoMetrics {
    double tiles[6]; // water% / lead / target / jitter / gap% / underrun
    double link[kDemoLinkCount];
};

DemoMetrics demo_metrics()
{
    DemoMetrics d;
    fill_demo_tiles(d.tiles);
    fill_demo_link(d.link);
    return d;
}

} // namespace

float mono_size(const UiState& s)
{
    // 比例与基线补偿都在 common/ui_format（server 端用同一份，数值列才对得齐）。
    return mono_size_for(s.appearance.font_size);
}

float mono_baseline_dy(const UiState& s)
{
    return mono_baseline_dy_for(s.font_mono, mono_size(s));
}

ImVec4 water_color(double level)
{
    if (level < 0.12) {
        return semantic_error();
    }
    if (level < 0.25) {
        return semantic_warn();
    }
    return ImGui::GetStyleColorVec4(ImGuiCol_Text);
}

const char* metric_label(MetricId id)
{
    return kMetricSpecs[metric_index(id)].label;
}

const char* metric_desc(MetricId id)
{
    return kMetricSpecs[metric_index(id)].desc;
}

std::string metric_text(const UiState& s, MetricId id)
{
    // 演示模式：一套拟真值（与真实会话同量级），任何阶段都能看全界面。
    if (s.demo) {
        const DemoMetrics demo = demo_metrics();
        char buf[64];
        switch (id) {
        case MetricId::WaterPct:
            std::snprintf(buf, sizeof(buf), "%.1f %%", demo.tiles[0] * 100.0);
            break;
        case MetricId::Slots:
            std::snprintf(buf, sizeof(buf), "%.0f / %.0f 槽", demo.link[0], demo.link[1]);
            break;
        case MetricId::Lead:
            std::snprintf(buf, sizeof(buf), "%.1f ms", demo.tiles[1]);
            break;
        case MetricId::Target:
            std::snprintf(buf, sizeof(buf), "%.1f ms", demo.tiles[2]);
            break;
        case MetricId::Underrun:
            std::snprintf(buf, sizeof(buf), "%.2f %%", demo.tiles[5] * 100.0);
            break;
        case MetricId::Glitches:
            std::snprintf(buf, sizeof(buf), "%.0f / %.0f", demo.link[6], demo.link[7]);
            break;
        case MetricId::Jitter:
            std::snprintf(buf, sizeof(buf), "%.1f ms", demo.tiles[3]);
            break;
        case MetricId::Gap:
            // tiles[4] 是比率（0.01 = 1%），与真实会话的 gap_ratio 同口径，必须 ×100。
            std::snprintf(buf, sizeof(buf), "%.2f %%", demo.tiles[4] * 100.0);
            break;
        case MetricId::RxRate:
            std::snprintf(buf, sizeof(buf), "%.0f 包/秒", demo.link[2]);
            break;
        case MetricId::RxBytes:
            // 拟真累计量：按包速 × 包长 × （已运行时间 + 一段"历史"）估一个，
            // 免得演示第一屏显示 0.00 MB 像没数据。
            std::snprintf(buf, sizeof(buf), "%.2f MB",
                demo.link[2] * 380.0 * (ImGui::GetTime() + 120.0) / (1024.0 * 1024.0));
            break;
        case MetricId::TxBytes:
            // 发送侧：客户端只发心跳与回执，量级是 KB。
            std::snprintf(buf, sizeof(buf), "%.2f KB",
                demo.link[2] * 4.0 * (ImGui::GetTime() + 120.0) / 1024.0);
            break;
        case MetricId::ReorderLate:
            std::snprintf(buf, sizeof(buf), "%.0f / %.0f", demo.link[4], demo.link[5]);
            break;
        case MetricId::Heartbeat:
            std::snprintf(buf, sizeof(buf), "%s", "正常");
            break;
        case MetricId::Playback:
            std::snprintf(buf, sizeof(buf), "%s", "运行中");
            break;
        }
        return buf;
    }

    // 真实会话：没有任何本次会话数据时一律 "-"（占位，不显示上一场残留）。
    if (s.phase != UiPhase::Connected || !s.session.live) {
        return "-";
    }
    const aqua::diagnostics::ClientDiagnosticsSnapshot& d = s.session.diag;
    const auto& po = d.playout;
    char buf[64];
    switch (id) {
    case MetricId::WaterPct:
        std::snprintf(buf, sizeof(buf), "%.1f %%", s.session.water_level * 100.0);
        break;
    case MetricId::Slots:
        // 已缓冲 vs 目标（槽）：lead p50 与当前 target 同除包时长，口径一致。
        {
            const double pms = s.session.packet_ms > 0.0 ? s.session.packet_ms : 1.0;
            std::snprintf(buf, sizeof(buf), "%.1f / %.1f 槽",
                po.lead_p50_ms / pms, po.target_ms / pms);
        }
        break;
    case MetricId::Lead:
        std::snprintf(buf, sizeof(buf), "%.1f ms", s.session.lead_ms);
        break;
    case MetricId::Target:
        std::snprintf(buf, sizeof(buf), "%.1f ms", s.session.target_ms);
        break;
    case MetricId::Underrun:
        std::snprintf(buf, sizeof(buf), "%.2f %%", po.underrun_ratio * 100.0);
        break;
    case MetricId::Glitches:
        // 恢复事件 = 重锚 + DropToTarget + Resync（u64 生产路径主要走 drop/resync）；
        // 掩盖 = PLC + fill 槽。分别显示，避免把不同单位相加。
        std::snprintf(buf, sizeof(buf), "%llu / %llu",
            static_cast<unsigned long long>(
                po.reanchor_count + po.drop_events + po.resync_events),
            static_cast<unsigned long long>(po.plc_slots + po.fill_slots));
        break;
    case MetricId::Jitter:
        std::snprintf(buf, sizeof(buf), "%.1f ms", s.session.jitter_ms);
        break;
    case MetricId::Gap:
        std::snprintf(buf, sizeof(buf), "%.2f %%", s.session.gap_ratio * 100.0);
        break;
    case MetricId::RxRate:
        std::snprintf(buf, sizeof(buf), "%.0f 包/秒", s.session.rx_rate);
        break;
    case MetricId::RxBytes:
        return format_bytes(d.net.transport.rx_bytes);
    case MetricId::TxBytes:
        return format_bytes(d.net.transport.tx_bytes);
    case MetricId::ReorderLate:
        std::snprintf(buf, sizeof(buf), "%llu / %llu",
            static_cast<unsigned long long>(d.net.estimator_reordered_packets),
            static_cast<unsigned long long>(d.net.estimator_late_packets));
        break;
    case MetricId::Heartbeat:
        // 显示**状态**而不是"距上次 ACK"：后者是相位量（心跳 1 s 一次、快照 500ms
        // 一采），天生在 0..1000ms 之间锯齿跳，放主页只会被当成"网络在抖"。
        // 原始毫秒数与阈值在设置→统计里。
        if (d.net.heartbeat_failed) {
            std::snprintf(buf, sizeof(buf), "%s", "中断");
        } else if (d.net.heartbeat_ack_misses > 0) {
            std::snprintf(buf, sizeof(buf), "缺 %u 次", d.net.heartbeat_ack_misses);
        } else {
            std::snprintf(buf, sizeof(buf), "%s", "正常");
        }
        break;
    case MetricId::Playback:
        std::snprintf(buf, sizeof(buf), "%s", d.playback_running ? "运行中" : "未运行");
        break;
    }
    return buf;
}

ImVec4 metric_color(const UiState& s, MetricId id)
{
    const ImVec4 normal = ImGui::GetStyleColorVec4(ImGuiCol_Text);
    const ImVec4 red = semantic_error();
    const ImVec4 yellow = semantic_warn();
    const bool placeholder = !s.demo && (s.phase != UiPhase::Connected || !s.session.live);
    if (placeholder) {
        return ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
    }

    if (s.demo) {
        const DemoMetrics demo = demo_metrics();
        switch (id) {
        case MetricId::WaterPct: return water_color(demo.tiles[0]);
        case MetricId::Slots:    return water_color(demo.link[1] > 0.0 ? demo.link[0] / demo.link[1] : 0.0);
        case MetricId::Underrun: return underrun_color(demo.tiles[5]);
        default:                 return normal;
        }
    }

    const aqua::diagnostics::ClientDiagnosticsSnapshot& d = s.session.diag;
    const auto& po = d.playout;
    switch (id) {
    case MetricId::WaterPct:
        return water_color(s.session.water_level);
    case MetricId::Slots:
        return water_color(po.target_ms > 0.0 ? po.lead_p50_ms / po.target_ms : 0.0);
    case MetricId::Underrun:
        return underrun_color(po.underrun_ratio);
    case MetricId::Glitches: {
        // 掩盖本身会伤人耳（PLC 上限 50 ms、重复末帧会嗡），所以非零即红；
        // 掩盖失败（plc_fail / decode_fail）是直接静音，更要红。
        const std::uint64_t concealed = po.plc_slots + po.fill_slots;
        return (po.reanchor_count > 0 || po.drop_events > 0 || po.resync_events > 0
                   || concealed > 0 || po.plc_fail_slots > 0 || po.decode_fail_slots > 0)
            ? red : normal;
    }
    case MetricId::RxRate:
        return (s.session.rx_rate < 1.0) ? red : normal;
    case MetricId::ReorderLate:
        if (d.net.estimator_late_packets > 0) {
            return red;
        }
        return (d.net.estimator_reordered_packets > 0) ? yellow : normal;
    case MetricId::Heartbeat:
        if (d.net.heartbeat_failed) {
            return red;
        }
        return (d.net.heartbeat_ack_misses > 0) ? yellow : normal;
    case MetricId::Playback:
        return d.playback_running ? normal : yellow;
    default:
        return normal;
    }
}

// ---- 指标网格（面板「缓冲」卡）----
// pairs_per_row 组 / 行；每组 = 「标签（左） ……… 数值（右）」。两组之间的间距
// 由列宽均分给出，标签与数值各自成一条竖线（2 组 = 4 条竖线），横平竖直。
void draw_metric_grid(const UiState& s, const MetricId* ids, int count, int pairs_per_row,
    float width, float* value_x)
{
    if (count <= 0 || pairs_per_row <= 0 || width <= 1.0f) {
        return;
    }
    const float dy = mono_baseline_dy(s);
    // 组与组之间留一条明显的间隔：数值右对齐到每组的右缘，没有间隔的话前一组的
    // 数值会和后一组的标签贴在一起（实测会撞）。
    const float gutter = 20.0f * ((s.dpi_scale > 0.0f) ? s.dpi_scale : 1.0f);
    const float pair_w = (width - gutter * static_cast<float>(pairs_per_row - 1))
        / static_cast<float>(pairs_per_row);
    const float right_gap = 6.0f * ((s.dpi_scale > 0.0f) ? s.dpi_scale : 1.0f);

    const ImVec2 origin = ImGui::GetCursorScreenPos();
    int row = 0;
    for (int i = 0; i < count; ++i) {
        const int col = i % pairs_per_row;
        if (col == 0 && i > 0) {
            ++row;
        }
        const float row_top = origin.y + ImGui::GetTextLineHeightWithSpacing() * static_cast<float>(row);
        const float pair_x = origin.x + (pair_w + gutter) * static_cast<float>(col);
        const float value_right = pair_x + pair_w - right_gap;

        // 先提交隐形按钮拿 hover（tooltip 用），再用 draw list 精确落字。
        ImGui::SetCursorScreenPos(ImVec2(pair_x, row_top));
        ImGui::PushID(i);
        ImGui::InvisibleButton("##metric", ImVec2(std::max(pair_w - right_gap, 1.0f),
            ImGui::GetTextLineHeight()));
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", metric_desc(ids[i]));
        }
        ImGui::PopID();

        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddText(ImVec2(pair_x, row_top), ImGui::GetColorU32(ImGuiCol_TextDisabled),
            metric_label(ids[i]));

        const std::string text = metric_text(s, ids[i]);
        ImGui::PushFont(s.font_mono, mono_size(s));
        const float value_w = ImGui::CalcTextSize(text.c_str()).x;
        ImGui::PopFont();
        const float value_x_screen = value_right - value_w;
        if (i == 0 && value_x != nullptr) {
            *value_x = value_x_screen - ImGui::GetWindowPos().x;
        }
        dl->AddText(s.font_mono, mono_size(s), ImVec2(value_x_screen, row_top + dy),
            ImGui::GetColorU32(metric_color(s, ids[i])), text.c_str());
    }

    // 占位 item：让后续内容从网格下方开始（网格是自绘的，没有自己的 item 高度）。
    const int rows = (count + pairs_per_row - 1) / pairs_per_row;
    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy(ImVec2(width, ImGui::GetTextLineHeightWithSpacing() * static_cast<float>(rows)));
}

namespace {

// 一张两列统计表的开 / 收（各分节共用同一宽度：键列固定 148px）。
// 尺寸策略一律 SizingStretchSame + 显式权重 1.0：值列只有一列，"Same" 就等于
// "吃掉剩余宽度"。**不要**靠 SizingStretchProp 的"按内容自动定权"——那条路要
// 等 imgui 在后续帧量完内容宽度，头几帧权重还是 0，值列会被压成几个像素（设置
// →统计的「说明」列、设置→高级的滑条列都这么塌过，2026-10-18 截图实测）。
bool begin_stat_table(const char* id)
{
    if (!ImGui::BeginTable(id, 2,
            ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg
                | ImGuiTableFlags_SizingStretchSame)) {
        return false;
    }
    ImGui::TableSetupColumn("key", ImGuiTableColumnFlags_WidthFixed, 112.0f);
    ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    return true;
}

// 「键 / 值」一行：值用等宽字（数字对齐）。
void stat_row_text(const UiState& s, const char* key, const std::string& text)
{
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(key);
    ImGui::TableNextColumn();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + mono_baseline_dy(s));
    ImGui::PushFont(s.font_mono, mono_size(s));
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopFont();
}

// 编码枚举 → 显示名（common/ui_format 唯一定义）。
std::string remote_encoding_name(int enc)
{
    return encoding_display_name(static_cast<aqua::audio::AudioEncoding>(enc));
}

} // namespace

// ---- 设置 → 统计 ----
// 覆盖 ClientDiagnosticsSnapshot 的全部字段组：会话/路由、网络、播放窗口、
// 源时钟、决策、播放消费、输出流、lead 趋势、延迟账本。GUI 只搬运与格式化，
// 不反解析会话摘要；断开后所有行显示 "-"（不显示上一场会话的残留）。
void draw_stats_tab(const UiState& s)
{
    const bool demo = s.demo;
    const bool live = (s.phase == UiPhase::Connected && s.session.live);
    const bool has_fmt = demo || (s.phase == UiPhase::Connected && !s.session.codec.empty());
    const auto& d = s.session.diag;

    if (demo) {
        ImGui::TextDisabled("演示模式：音频格式与实时指标是拟真值，其余诊断行为占位。");
    } else if (live) {
        ImGui::TextDisabled("会话进行中：诊断快照每 500 ms 刷新一次。");
    } else {
        ImGui::TextDisabled("未连接：以下为占位（-），连上后原地填入本次会话的数据。");
    }
    ImGui::Dummy(ImVec2(0.0f, 4.0f));

    const auto text = [live](std::string value) {
        return (live && !value.empty()) ? std::move(value) : std::string("-");
    };
    const auto u64 = [](std::uint64_t value) {
        return static_cast<unsigned long long>(value);
    };
    const auto runtime_state_text = [](aqua::runtime::RuntimeState state) -> const char* {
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
    };
    const auto playback_state_text = [](aqua::audio::PlaybackState state) -> const char* {
        using aqua::audio::PlaybackState;
        switch (state) {
        case PlaybackState::Inactive:  return "未启动";
        case PlaybackState::Starting:  return "启动中";
        case PlaybackState::Running:   return "运行中";
        case PlaybackState::Switching: return "切换中";
        case PlaybackState::Fatal:     return "终态失败";
        }
        return "未知";
    };
    const auto playout_state_text = [](std::uint32_t state) -> const char* {
        switch (static_cast<aqua::audio::PlayoutState>(state)) {
        case aqua::audio::PlayoutState::Prebuffer:     return "预缓冲";
        case aqua::audio::PlayoutState::Content:       return "常规播放";
        case aqua::audio::PlayoutState::Conceal:       return "掩盖中";
        case aqua::audio::PlayoutState::Starved:       return "无内容";
        case aqua::audio::PlayoutState::SourceSilence: return "源静默";
        case aqua::audio::PlayoutState::DropToTarget:  return "降档";
        case aqua::audio::PlayoutState::Resync:        return "重同步";
        }
        return "未知";
    };
    const auto route_text = [](aqua::audio::RouteIntentOwner owner) -> const char* {
        switch (owner) {
        case aqua::audio::RouteIntentOwner::None:        return "跟随系统";
        case aqua::audio::RouteIntentOwner::Application: return "应用钉住";
        case aqua::audio::RouteIntentOwner::User:        return "用户钉住";
        }
        return "未知";
    };
    const auto switch_outcome_text = [](aqua::audio::SwitchOutcome outcome) -> const char* {
        switch (outcome) {
        case aqua::audio::SwitchOutcome::None:             return "未切换";
        case aqua::audio::SwitchOutcome::Switched:         return "已切换";
        case aqua::audio::SwitchOutcome::RolledBack:       return "已回滚";
        case aqua::audio::SwitchOutcome::FellBackToSystem: return "降级到系统默认";
        case aqua::audio::SwitchOutcome::Fatal:            return "终态失败";
        case aqua::audio::SwitchOutcome::RetryPending:     return "回滚重试挂起";
        }
        return "未知";
    };
    const auto drop_reason_text = [](std::uint32_t reason) -> const char* {
        switch (static_cast<aqua::audio::DropReason>(reason)) {
        case aqua::audio::DropReason::None:            return "无";
        case aqua::audio::DropReason::HighWater:       return "高水位";
        case aqua::audio::DropReason::StarvedOow:      return "越窗";
        case aqua::audio::DropReason::StarvedStuck:    return "卡死";
        case aqua::audio::DropReason::HoldTimeout:     return "hold 超时";
        case aqua::audio::DropReason::ForwardReanchor: return "前向重锚";
        }
        return "未知";
    };
    const auto reanchor_reason_text = [](std::int32_t reason) -> const char* {
        switch (static_cast<aqua::audio::PlayoutReanchorReason>(reason)) {
        case aqua::audio::PlayoutReanchorReason::None:              return "无";
        case aqua::audio::PlayoutReanchorReason::OutOfWindowBurst:  return "越窗突发";
        case aqua::audio::PlayoutReanchorReason::TimestampJump:     return "时间戳跳变";
        case aqua::audio::PlayoutReanchorReason::LateBurst:         return "迟到突发";
        }
        return "未知";
    };
    const auto gap_cause_text = [](std::int32_t cause) -> const char* {
        switch (static_cast<aqua::audio::GapCause>(cause)) {
        case aqua::audio::GapCause::Source:  return "源断档";
        case aqua::audio::GapCause::Network: return "网络";
        case aqua::audio::GapCause::Unknown:
        default:                             return "未知";
        }
    };
    const auto rate_state_text = [](std::uint32_t state) -> const char* {
        switch (static_cast<aqua::audio::RateLoopState>(state)) {
        case aqua::audio::RateLoopState::Freeze: return "冻结";
        case aqua::audio::RateLoopState::Reset:  return "复位";
        case aqua::audio::RateLoopState::Normal:
        default:                                 return "正常";
        }
    };
    const auto stream_backend_text = [](aqua::audio::AudioStreamInfo::Backend backend) -> const char* {
        using aqua::audio::AudioStreamInfo;
        switch (backend) {
        case AudioStreamInfo::Backend::AAudio: return "AAudio";
        case AudioStreamInfo::Backend::Wasapi: return "WASAPI";
        case AudioStreamInfo::Backend::None:
        default:                               return "未运行";
        }
    };
    const auto performance_text = [](std::int32_t mode) -> const char* {
        using aqua::audio::AudioStreamInfo;
        switch (mode) {
        case AudioStreamInfo::kPerformanceLowLatency:  return "低延迟";
        case AudioStreamInfo::kPerformancePowerSaving: return "省电";
        case AudioStreamInfo::kPerformanceNone:        return "无";
        default:                                       return "-";
        }
    };
    const auto remote_packet_ms = [&d]() -> double {
        if (d.remote.sample_rate == 0 || d.remote.frame_count == 0) {
            return 0.0;
        }
        return static_cast<double>(d.remote.frame_count) * 1000.0 / d.remote.sample_rate;
    };

    // ---- 运行时与格式契约（对称 server 的「运行时与音频契约」：一行一指标）----
    ImGui::SeparatorText("运行时与格式契约");
    {
        // 会话固定事实：连上就不变。演示模式用拟真值，其余取会话快照。
        const DemoFormat demo_fmt = demo_format();
        const std::string codec = demo ? std::string(demo_fmt.codec) : s.session.codec;
        const int sr = demo ? demo_fmt.sample_rate : s.session.sample_rate;
        const int ch = demo ? demo_fmt.channels : s.session.channels;
        const int kbps = demo ? demo_fmt.bitrate_kbps : s.session.bitrate_kbps;
        const double packet_ms = demo ? demo_fmt.packet_ms : s.session.packet_ms;
        const std::string encoding = demo ? std::string(demo_fmt.encoding) : s.session.encoding;

        if (begin_stat_table("##stats_format")) {
            // 运行时状态（对称 server 同序）。
            stat_row_text(s, "运行时", text(std::string(runtime_state_text(d.state))));
            stat_row_text(s, "音频错误", text(std::string(aqua::audio::audio_error_name(
                d.switch_result.last_error))));
            stat_row_text(s, "诊断格式", text(format_printf("%d",
                aqua::diagnostics::ClientDiagnosticsSnapshot::kDiagFormat)));
            stat_row_text(s, "播放运行", text(std::string(d.playback_running ? "是" : "否")));
            stat_row_text(s, "播放状态", text(std::string(playback_state_text(d.playback_state))));
            // 格式六元组：一行一指标。
            stat_row_text(s, "编码", text(has_fmt ? codec : "-"));
            stat_row_text(s, "采样率", text(has_fmt ? format_sample_rate(sr) : "-"));
            stat_row_text(s, "声道", text(has_fmt ? format_channels(ch) : "-"));
            stat_row_text(s, "编码输入", text(has_fmt ? encoding : "-"));
            stat_row_text(s, "码率", text((has_fmt && kbps > 0) ? format_printf("%d kbps", kbps) : "-"));
            stat_row_text(s, "每包时长", text((has_fmt && packet_ms > 0.0)
                ? format_ms(packet_ms) : "-"));
            ImGui::EndTable();
        }
        ImGui::TextDisabled("由服务端在握手时下发，整场不变；改服务端配置后需重新连接。");
    }
    // ---- 实时指标（主面板 14 项的同口径全表）----
    ImGui::SeparatorText("实时指标");
    if (begin_stat_table("##stats_metrics")) {
        for (int i = 0; i < kMetricIdCount; ++i) {
            const MetricId id = static_cast<MetricId>(i);
            stat_row_text(s, metric_label(id), metric_text(s, id));
        }
        ImGui::EndTable();
    }

    // ---- 会话 / 路由 ----
    // ---- 会话（对称 server 的「会话」段：一行一指标）----
    ImGui::SeparatorText("会话");
    if (begin_stat_table("##stats_session")) {
        stat_row_text(s, "会话号", text(s.session.session_id != 0
                ? format_printf("0x%08X", static_cast<unsigned>(s.session.session_id))
                : std::string()));
        // 流号与 SSRC 同属一条流的身份，强相关放一行。
        stat_row_text(s, "流 / SSRC", text(s.session.stream_id != 0
                ? format_printf("#%u / 0x%08X", s.session.stream_id,
                      static_cast<unsigned>(s.session.ssrc))
                : std::string()));
        stat_row_text(s, "数据面", text(s.session.data_plane));
        stat_row_text(s, "路由", text(std::string(route_text(d.route_mode))));
        const std::string requested = d.requested_device_id.value();
        stat_row_text(s, "请求设备", text(requested.empty() ? std::string("跟随系统") : requested));
        const std::string actual = d.stream.device_id.value();
        stat_row_text(s, "实际设备", text(actual.empty() ? std::string("-") : actual));
        stat_row_text(s, "切换序号", text(format_printf("%u", d.switch_seq)));
        // 最近切换：结果 + 原因 + 耗时是一笔事务的三个面，强相关放一行。
        stat_row_text(s, "最近切换", text(d.switch_result.outcome
                == aqua::audio::SwitchOutcome::None
            ? std::string("尚无")
            : format_printf("%s / %s / %u ms",
                  switch_outcome_text(d.switch_result.outcome),
                  aqua::audio::audio_error_name(d.switch_result.last_error),
                  d.switch_result.duration_ms)));
        // 请求参数：codec / 打包 / Opus 码率是一次请求的三个面，强相关放一行。
        const char* request_codec = s.request_codec_index == 1 ? "PCM"
            : (s.request_codec_index == 2 ? "Opus" : "跟随服务端");
        const std::string request_packet = s.request_packet_ms > 0.0
            ? format_ms(s.request_packet_ms)
            : std::string("自动");
        const std::string request_opus = s.request_opus_kbps > 0
            ? std::to_string(s.request_opus_kbps) + " kbps"
            : std::string("自动");
        stat_row_text(s, "请求", text(format_printf("%s / 打包 %s / Opus %s",
            request_codec, request_packet.c_str(), request_opus.c_str())));
        // 远端格式：一行一指标（与上面的格式六元组同构）。
        const bool has_remote = d.remote.sample_rate > 0;
        stat_row_text(s, "远端编码", text(has_remote
                ? std::string(remote_encoding_name(d.remote.encoding))
                : std::string("-")));
        stat_row_text(s, "远端采样率", text(has_remote
                ? format_sample_rate(static_cast<int>(d.remote.sample_rate))
                : std::string("-")));
        stat_row_text(s, "远端声道", text(has_remote
                ? format_channels(static_cast<int>(d.remote.channels))
                : std::string("-")));
        stat_row_text(s, "远端码率", text(has_remote && d.remote.bitrate_kbps > 0
                ? format_printf("%u kbps", d.remote.bitrate_kbps)
                : std::string("-")));
        stat_row_text(s, "远端每包", text(has_remote ? format_ms(remote_packet_ms())
                : std::string("-")));
        ImGui::EndTable();
    }
    // ---- 网络（对称 server 的「网络」段：一行一指标，传输计数顺序两端一致）----
    ImGui::SeparatorText("网络");
    if (begin_stat_table("##stats_net")) {
        const auto& t = d.net.transport;
        // 传输计数：与 server 的「数据面（合计）」同一组名字、同一顺序。
        stat_row_text(s, "收包", text(format_printf("%llu", u64(t.rx_packets))));
        stat_row_text(s, "收字节", text(format_bytes(t.rx_bytes)));
        stat_row_text(s, "收错误", text(format_printf("%llu", u64(t.rx_errors))));
        stat_row_text(s, "不可达", text(format_printf("%llu", u64(t.rx_unreachable))));
        stat_row_text(s, "发包", text(format_printf("%llu", u64(t.tx_packets))));
        stat_row_text(s, "发字节", text(format_bytes(t.tx_bytes)));
        stat_row_text(s, "发错误", text(format_printf("%llu", u64(t.tx_errors))));
        stat_row_text(s, "发丢弃", text(format_printf("%llu", u64(t.tx_dropped))));
        stat_row_text(s, "入队失败", text(format_printf("%llu", u64(t.tx_enqueue_failures))));
        stat_row_text(s, "发送队列深度", text(format_printf("%zu", t.tx_queue_depth)));
        // 接收退避：两个量强相关（退避阶梯的控制变量 + 最近一次错误码）。
        stat_row_text(s, "接收退避", text(format_printf("连续 %u 次 / 错误码 %d",
            d.net_ex.rx_consecutive_errors, d.net_ex.rx_last_error_code)));
        // 心跳（客户端是发送方：建连 + 稳态探活）。
        stat_row_text(s, "心跳 ACK", text(format_printf("%llu", u64(d.net.heartbeat_ack_count))));
        stat_row_text(s, "连续 miss", text(format_printf("%u", d.net.heartbeat_ack_misses)));
        stat_row_text(s, "距上次 ACK", text(format_printf("%lld ms",
            static_cast<long long>(d.net.heartbeat_ack_age_ms))));
        stat_row_text(s, "心跳失败", text(std::string(d.net.heartbeat_failed ? "是" : "否")));
        stat_row_text(s, "握手发送", text(format_printf("%llu",
            u64(d.net.heartbeat_handshake_send_attempts))));
        stat_row_text(s, "miss 事件", text(format_printf("%llu",
            u64(d.net.heartbeat_ack_miss_events))));
        // datagram 分类。
        stat_row_text(s, "音频帧", text(format_printf("%llu", u64(d.net.audio_frames_accepted))));
        stat_row_text(s, "缺口事件", text(format_printf("%llu",
            u64(d.net.rx_audio_sequence_gap_events))));
        stat_row_text(s, "缺帧", text(format_printf("%llu",
            u64(d.net.rx_audio_sequence_missing_frames))));
        stat_row_text(s, "格式错误", text(format_printf("%llu", u64(d.net.malformed_datagrams))));
        stat_row_text(s, "未知发送者", text(format_printf("%llu",
            u64(d.net.unexpected_sender_datagrams))));
        stat_row_text(s, "错会话 ACK", text(format_printf("%llu", u64(d.net.wrong_session_acks))));
        stat_row_text(s, "载荷不符", text(format_printf("%llu",
            u64(d.net.audio_payload_mismatches))));
        stat_row_text(s, "非音频", text(format_printf("%llu", u64(d.net.non_audio_datagrams))));
        // estimator（纯观测）。
        stat_row_text(s, "est 包", text(format_printf("%llu", u64(d.net_ex.estimator_packets))));
        stat_row_text(s, "est 缺口", text(format_printf("%llu", u64(d.net_ex.estimator_gap_events))));
        stat_row_text(s, "est 缺包", text(format_printf("%llu",
            u64(d.net_ex.estimator_missing_packets))));
        stat_row_text(s, "est 时间线跳变", text(format_printf("%llu",
            u64(d.net_ex.estimator_timeline_gap_events))));
        stat_row_text(s, "est 跳帧", text(format_printf("%llu",
            u64(d.net_ex.estimator_timeline_gap_packets))));
        stat_row_text(s, "est jitter", text(format_ms(d.net.estimator_jitter_ms)));
        stat_row_text(s, "est base delay", text(format_ms(d.net.estimator_base_delay_ms)));
        stat_row_text(s, "est transit", text(format_ms(d.net.estimator_transit_ms)));
        stat_row_text(s, "est transit level", text(format_ms(d.net.estimator_transit_level_ms)));
        stat_row_text(s, "est 台阶事件", text(format_printf("%llu",
            u64(d.net.estimator_transit_step_events))));
        stat_row_text(s, "est 最近台阶", text(format_ms(d.net.estimator_last_transit_step_ms)));
        stat_row_text(s, "乱序", text(format_printf("%llu", u64(d.net.estimator_reordered_packets))));
        stat_row_text(s, "重复", text(format_printf("%llu", u64(d.net.estimator_duplicate_packets))));
        stat_row_text(s, "迟到", text(format_printf("%llu", u64(d.net.estimator_late_packets))));
        // marker。
        stat_row_text(s, "marker 收到", text(format_printf("%llu",
            u64(d.net_ex.markers_received))));
        stat_row_text(s, "marker 记录", text(format_printf("%llu",
            u64(d.net_ex.estimator_markers_noted))));
        stat_row_text(s, "marker 确认跳变", text(format_printf("%llu",
            u64(d.net_ex.estimator_marker_confirmed_skips))));
        stat_row_text(s, "marker 仅启发式", text(format_printf("%llu",
            u64(d.net_ex.estimator_marker_heuristic_only_skips))));
        stat_row_text(s, "marker 仅 marker", text(format_printf("%llu",
            u64(d.net_ex.estimator_marker_only_skips))));
        // loss 分账。
        stat_row_text(s, "纯丢", text(format_printf("%llu",
            u64(d.net_ex.estimator_loss_pure_events))));
        stat_row_text(s, "早到", text(format_printf("%llu",
            u64(d.net_ex.estimator_loss_early_events))));
        stat_row_text(s, "迟到丢失", text(format_printf("%llu",
            u64(d.net_ex.estimator_loss_delay_events))));
        // 对端。
        stat_row_text(s, "对端", text(d.net_ex.learned_peer_endpoint.empty()
                ? std::string("-")
                : d.net_ex.learned_peer_endpoint));
        stat_row_text(s, "IP 族", text(format_printf("%d", d.net_ex.udp_family)));
        stat_row_text(s, "base 已定", text(std::string(d.net_ex.estimator_base_set ? "是" : "否")));
        ImGui::EndTable();
    }
    // ---- 播放窗口（client 独有：数据处理流程第一段）----
    ImGui::SeparatorText("播放窗口");
    if (begin_stat_table("##stats_playout")) {
        const auto& po = d.playout;
        stat_row_text(s, "启用", text(std::string(po.enabled ? "是" : "否")));
        stat_row_text(s, "播放状态", text(std::string(playout_state_text(po.playout_state))));
        stat_row_text(s, "已锚定", text(std::string(po.anchored ? "是" : "否")));
        stat_row_text(s, "播放序号", text(format_printf("%llu", u64(po.play_sequence))));
        stat_row_text(s, "epoch", text(format_printf("%llu", u64(po.epoch))));
        // 策略开关。
        const char* rate_state = s.demo ? (s.playout_rate_control ? "开" : "关")
            : (s.session.rate_control_active ? "开"
                : (s.playout_rate_control ? "关（编码不支持）" : "关"));
        stat_row_text(s, "速率控制", text(std::string(rate_state)));
        stat_row_text(s, "掩盖", text(std::string(s.playout_concealment ? "开" : "关")));
        stat_row_text(s, "拼接", text(std::string(s.playout_splice ? "开" : "关")));
        stat_row_text(s, "端点水位", text(format_printf("%.2f", s.endpoint_padding_periods)));
        // 容量几何。
        stat_row_text(s, "容量槽", text(format_printf("%u", po.capacity_slots)));
        stat_row_text(s, "容量时长", text(format_ms(po.capacity_slots * po.packet_ms)));
        stat_row_text(s, "每槽", text(format_ms(po.packet_ms)));
        // 前沿：frontier 与 media_frontier 是同一前沿的两种口径，强相关放一行。
        stat_row_text(s, "前沿", text(format_printf("%llu / media %llu",
            u64(po.frontier), u64(po.media_frontier))));
        // lead：槽/毫秒是同一量的两种单位，强相关放一行；p50/p99/超双目标各一行。
        stat_row_text(s, "lead", text(format_printf("%u 槽 / %.2f ms",
            po.lead_slots, po.lead_ms)));
        stat_row_text(s, "lead p50", text(format_ms(po.lead_p50_ms)));
        stat_row_text(s, "lead p99", text(format_ms(po.lead_p99_ms)));
        stat_row_text(s, "超双目标", text(format_printf("%llu", u64(po.lead_over_double_target))));
        // target：槽/毫秒同一量两种单位。
        stat_row_text(s, "target", text(format_printf("%u 槽 / %.2f ms",
            po.target_slots, po.target_ms)));
        stat_row_text(s, "初始 target", text(format_ms(po.init_target_ms)));
        stat_row_text(s, "target 变更", text(format_printf("%llu", u64(po.target_changes))));
        // 开播。
        stat_row_text(s, "起始 lead", text(format_ms(po.start_lead_ms)));
        stat_row_text(s, "开播跳过", text(format_ms(po.start_skip_ms)));
        stat_row_text(s, "前推", text(format_printf("%llu", u64(po.forward_jumps))));
        // 重锚。
        stat_row_text(s, "重锚次数", text(format_printf("%llu", u64(po.reanchor_count))));
        stat_row_text(s, "重锚原因", text(std::string(reanchor_reason_text(po.last_reanchor_reason))));
        stat_row_text(s, "前向重锚", text(format_printf("%llu", u64(po.forward_reanchors))));
        stat_row_text(s, "流重启重锚", text(format_printf("%llu", u64(po.stream_restart_reanchors))));
        stat_row_text(s, "deficit 触发", text(format_printf("%llu", u64(po.reanchor_deficit_posts))));
        stat_row_text(s, "连续触发", text(format_printf("%llu", u64(po.reanchor_consecutive_posts))));
        stat_row_text(s, "分数触发", text(format_printf("%llu", u64(po.reanchor_fraction_posts))));
        stat_row_text(s, "冷却压制", text(format_printf("%llu", u64(po.reanchor_suppressed_cooldown))));
        stat_row_text(s, "gate 压制", text(format_printf("%llu", u64(po.reanchor_suppressed_gate))));
        // 时钟。
        stat_row_text(s, "速率比", text(format_printf("%.5f", po.rate_ratio)));
        stat_row_text(s, "drift", text(format_printf("%.1f ppm", po.drift_ppm)));
        stat_row_text(s, "drift 有效", text(std::string(po.drift_valid ? "是" : "否")));
        stat_row_text(s, "bl_ewma", text(format_ms(po.bl_ewma_ms)));
        stat_row_text(s, "速率积分", text(format_printf("%.3f", po.rate_integral)));
        // 地板。
        stat_row_text(s, "drift 地板", text(format_ms(po.drift_floor_ms)));
        stat_row_text(s, "target 地板", text(format_ms(po.target_floor_ms)));
        stat_row_text(s, "gap p99", text(format_ms(po.arrival_gap_p99_ms)));
        // 锁死几何。
        stat_row_text(s, "play_floor", text(format_printf("%llu", u64(po.play_floor_slot))));
        stat_row_text(s, "arrival ahead", text(format_printf("%lld",
            static_cast<long long>(po.arrival_ahead_slots))));
        stat_row_text(s, "连续 OOW", text(format_printf("%u", po.consecutive_oow)));
        stat_row_text(s, "T_max", text(format_printf("%u 槽", po.max_target_slots)));
        stat_row_text(s, "headroom", text(format_printf("%u 槽", po.target_headroom_slots)));
        // 最近 Drop：一笔事务的四个面，强相关放一行。
        stat_row_text(s, "最近 Drop", text(format_printf("%s / T %u 槽 / gen %llu / lead %u 槽",
            drop_reason_text(po.last_drop_reason), po.last_drop_target_slots,
            u64(po.last_drop_target_gen), po.last_drop_lead_slots)));
        // 延迟。
        stat_row_text(s, "播放年龄", text(format_ms(po.playout_age_ms)));
        stat_row_text(s, "年龄 p99", text(format_ms(po.playout_age_p99_ms)));
        stat_row_text(s, "年龄 max", text(format_ms(po.playout_age_max_ms)));
        stat_row_text(s, "端到端", text(format_ms(po.e2e_ms)));
        // 解码。
        stat_row_text(s, "解码均值", text(format_printf("%.1f µs", po.decode_mean_us)));
        stat_row_text(s, "解码 p99", text(format_printf("%.1f µs", po.decode_p99_us)));
        stat_row_text(s, "解码 max", text(format_printf("%.1f µs", po.decode_max_us)));
        // 消费。
        stat_row_text(s, "pull 次数", text(format_printf("%llu", u64(po.pull_calls))));
        stat_row_text(s, "pull 帧", text(format_printf("%llu", u64(po.pull_frames))));
        stat_row_text(s, "pull 静音", text(format_printf("%llu", u64(po.pull_silence_frames))));
        // 缺失与掩盖。
        stat_row_text(s, "missing 槽", text(format_printf("%llu", u64(po.missing_slots))));
        stat_row_text(s, "marker 槽", text(format_printf("%llu", u64(po.marker_slots))));
        stat_row_text(s, "late", text(format_printf("%llu", u64(po.late))));
        stat_row_text(s, "越窗", text(format_printf("%llu", u64(po.out_of_window))));
        stat_row_text(s, "plc 槽", text(format_printf("%llu", u64(po.plc_slots))));
        stat_row_text(s, "fill 槽", text(format_printf("%llu", u64(po.fill_slots))));
        stat_row_text(s, "plc 失败", text(format_printf("%llu", u64(po.plc_fail_slots))));
        stat_row_text(s, "解码失败", text(format_printf("%llu", u64(po.decode_fail_slots))));
        stat_row_text(s, "underrun 占比", text(format_printf("%.2f%%", po.underrun_ratio * 100.0)));
        stat_row_text(s, "fill duty", text(format_printf("%.2f%%", po.fill_duty * 100.0)));
        stat_row_text(s, "源断档掩盖", text(format_printf("%llu", u64(po.conceal_source_slots))));
        stat_row_text(s, "网络丢失掩盖", text(format_printf("%llu", u64(po.conceal_loss_slots))));
        stat_row_text(s, "渲染断流", text(format_printf("%llu", u64(po.render_gap_events))));
        // 恢复。
        stat_row_text(s, "drop 次数", text(format_printf("%llu", u64(po.drop_events))));
        stat_row_text(s, "drop 帧", text(format_printf("%llu", u64(po.drop_frames))));
        stat_row_text(s, "resync 次数", text(format_printf("%llu", u64(po.resync_events))));
        // 观测。
        stat_row_text(s, "rate 饱和", text(format_printf("%llu", u64(po.obs_rate_saturated))));
        stat_row_text(s, "late deficit", text(format_printf("%lld",
            static_cast<long long>(po.obs_late_deficit))));
        stat_row_text(s, "target 代次", text(format_printf("%llu", u64(po.target_generation))));
        stat_row_text(s, "rate 状态", text(std::string(rate_state_text(po.rate_state))));
        stat_row_text(s, "已饱和", text(std::string(po.rate_saturated ? "是" : "否")));
        ImGui::EndTable();
    }
    // ---- 源时钟（client 独有）----
    ImGui::SeparatorText("源时钟");
    if (begin_stat_table("##stats_source_clock")) {
        const auto& sc = d.source_clock;
        stat_row_text(s, "有效", text(std::string(sc.valid ? "是" : "否")));
        stat_row_text(s, "代次", text(format_printf("%llu", u64(sc.generation))));
        stat_row_text(s, "gap 原因", text(std::string(gap_cause_text(sc.gap_cause))));
        stat_row_text(s, "源静默", text(std::string(sc.source_silence ? "是" : "否")));
        stat_row_text(s, "媒体前沿", text(format_printf("%llu", u64(sc.frontier_media))));
        stat_row_text(s, "精确源前沿", text(format_printf("%llu", u64(sc.exact_source_media))));
        stat_row_text(s, "播放头媒体", text(format_printf("%llu", u64(sc.playhead_media))));
        stat_row_text(s, "marker 媒体", text(format_printf("%llu", u64(sc.marker_media))));
        stat_row_text(s, "loss 事件", text(format_printf("%llu", u64(sc.loss_events))));
        stat_row_text(s, "late deficit", text(format_printf("%lld",
            static_cast<long long>(sc.late_deficit))));
        ImGui::EndTable();
    }
    // ---- 决策（client 独有）----
    ImGui::SeparatorText("决策");
    if (begin_stat_table("##stats_decision")) {
        const auto& pd = d.playout_decision;
        stat_row_text(s, "模式", text(pd.adaptive
                ? std::string("自适应")
                : format_printf("固定 %.2f ms", pd.fixed_target_ms)));
        // 几何地板：槽/毫秒同一量两种单位，强相关放一行。
        stat_row_text(s, "几何地板", text(format_printf("%u 槽 / %.1f ms",
            pd.geometric_floor_slots, pd.geometric_floor_slots * d.playout.packet_ms)));
        stat_row_text(s, "尾部 p99", text(format_ms(pd.tail_p99_ms)));
        stat_row_text(s, "尾部样本", text(format_printf("%llu", u64(pd.tail_samples))));
        stat_row_text(s, "stall 次数", text(format_printf("%llu", u64(pd.stall_events))));
        stat_row_text(s, "stall 峰值", text(format_ms(pd.stall_peak_ms)));
        stat_row_text(s, "最近 stall", text(format_ms(pd.last_stall_gap_ms)));
        stat_row_text(s, "到达间隔", text(format_ms(pd.arrival_interval_ms)));
        ImGui::EndTable();
    }
    // ---- 播放消费（client 独有）----
    ImGui::SeparatorText("播放消费");
    if (begin_stat_table("##stats_playback")) {
        const auto& pb = d.playback;
        stat_row_text(s, "pull 次数", text(format_printf("%llu", u64(pb.pull_calls))));
        stat_row_text(s, "pull 帧", text(format_printf("%llu", u64(pb.pull_frames))));
        stat_row_text(s, "pull 静音", text(format_printf("%llu", u64(pb.pull_silence_frames))));
        stat_row_text(s, "格式溢出", text(format_printf("%llu", u64(pb.format_stage_overflows))));
        const auto& pe = d.playback_ex;
        stat_row_text(s, "过期丢弃", text(format_printf("%llu", u64(pe.stale_events_dropped))));
        stat_row_text(s, "空事件", text(format_printf("%llu", u64(pe.empty_event_skips))));
        stat_row_text(s, "catchup 帧", text(format_printf("%u", pe.catchup_frames)));
        stat_row_text(s, "catchup 最大", text(format_printf("%u", pe.catchup_frames_max)));
        stat_row_text(s, "回调请求帧", text(format_printf("%u", pe.callback_frames)));
        stat_row_text(s, "系统改采样率", text(std::string(pe.sample_rate_adjusted ? "是" : "否")));
        stat_row_text(s, "回调耗时", text(format_printf("%.1f µs",
            static_cast<double>(pe.callback_cost_ns) / 1000.0)));
        stat_row_text(s, "回调耗时最大", text(format_printf("%.1f µs",
            static_cast<double>(pe.callback_cost_max_ns) / 1000.0)));
        stat_row_text(s, "回调超时", text(format_printf("%llu", u64(pe.callback_overruns))));
        ImGui::EndTable();
    }
    // ---- 输出流（client 独有）----
    ImGui::SeparatorText("输出流");
    if (begin_stat_table("##stats_stream")) {
        const auto& st = d.stream;
        const auto& ex = d.stream_ex;
        stat_row_text(s, "后端", text(std::string(stream_backend_text(st.backend))));
        stat_row_text(s, "性能模式", text(std::string(performance_text(st.performance_mode))));
        stat_row_text(s, "采样率", text(format_sample_rate(static_cast<int>(st.sample_rate))));
        stat_row_text(s, "声道", text(format_printf("%u", st.channels)));
        stat_row_text(s, "burst 帧", text(format_printf("%u", st.frames_per_burst)));
        stat_row_text(s, "缓冲容量", text(format_printf("%u 帧", st.buffer_capacity_frames)));
        stat_row_text(s, "缓冲大小", text(format_printf("%u 帧", st.buffer_size_frames)));
        stat_row_text(s, "输出压帧", text(format_printf("%u 帧", st.output_buffering_frames)));
        // 引擎周期：五个几何值是同一配置面，强相关放一行。
        stat_row_text(s, "引擎周期", text(format_printf("选定 %u / 默认 %u / 基本 %u / 最小 %u / 最大 %u",
            ex.engine_period_frames, ex.engine_period_default_frames,
            ex.engine_period_fundamental_frames, ex.engine_period_min_frames,
            ex.engine_period_max_frames)));
        stat_row_text(s, "引擎重采样", text(std::string(ex.engine_resampling ? "是" : "否")));
        stat_row_text(s, "mix 采样率", text(format_printf("%u Hz", ex.mix_sample_rate)));
        stat_row_text(s, "mix 声道", text(format_printf("%u", ex.mix_channels)));
        stat_row_text(s, "端点延迟", text(format_printf("%.1f µs",
            static_cast<double>(ex.endpoint_latency_ns) / 1000.0)));
        stat_row_text(s, "时钟位置", text(format_printf("%llu", u64(ex.clock_position_ticks))));
        stat_row_text(s, "时钟频率", text(format_printf("%llu Hz", u64(ex.clock_frequency_hz))));
        stat_row_text(s, "回调次数", text(format_printf("%llu", u64(st.callback_count))));
#ifdef _WIN32
        // WASAPI 不统计 xrun；0 是"未统计"哨兵，不能显示成真实测量值。
        stat_row_text(s, "xrun", text(std::string("—")));
#else
        stat_row_text(s, "xrun", text(format_printf("%llu", u64(st.xrun_count))));
#endif
        stat_row_text(s, "当前 padding", text(format_printf("%u 帧", st.current_padding_frames)));
        stat_row_text(s, "设备", text(st.device_id.value()));
        ImGui::EndTable();
    }
    // ---- lead 趋势（client 独有）----
    ImGui::SeparatorText("lead 趋势");
    if (begin_stat_table("##stats_lead_trend")) {
        const auto& lt = d.lead_trend;
        stat_row_text(s, "斜率", text(format_printf("%.2f ms/min", lt.slope_ms_per_min)));
        stat_row_text(s, "样本数", text(format_printf("%u", lt.samples)));
        stat_row_text(s, "窗口", text(format_printf("%.0f s", lt.window_seconds)));
        stat_row_text(s, "水位均值", text(format_ms(lt.mean_ms)));
        stat_row_text(s, "水位最小", text(format_ms(lt.min_ms)));
        stat_row_text(s, "水位最大", text(format_ms(lt.max_ms)));
        stat_row_text(s, "残差", text(format_ms(lt.residual_std_ms)));
        ImGui::EndTable();
    }
    // ---- 延迟账本 ----
    ImGui::SeparatorText("延迟账本");
    if (begin_stat_table("##stats_ledger")) {
        if (!live || d.ledger.empty()) {
            stat_row_text(s, "账本", "-");
        } else {
            for (std::size_t i = 0; i < d.ledger.count(); ++i) {
                const auto& stage = d.ledger.stages()[i];
                std::string label = stage.name != nullptr ? stage.name : "?";
                if (label == "dec") {
                    label = "解码";
                } else if (label == "store") {
                    label = "存储等待";
                } else if (label == "ep") {
                    label = "端点缓冲";
                }
                if (!stage.counted) {
                    label += "（参考）";
                }
                stat_row_text(s, label.c_str(),
                    stage.known ? format_ms(stage.ms) : std::string("未埋点"));
            }
            stat_row_text(s, "各段之和", format_ms(d.ledger.sum_ms()));
            stat_row_text(s, "总延迟", d.ledger.total_measured()
                    ? format_ms(d.ledger.total_ms())
                    : format_ms(d.ledger.sum_ms()) + "（无独立测量，等于各段之和）");
            stat_row_text(s, "未归因", format_ms(d.ledger.unaccounted_ms()));
        }
        ImGui::EndTable();
    }

    ImGui::Dummy(ImVec2(0.0f, 4.0f));
    ImGui::TextDisabled("字段口径与 CLI / Android / C API 一致（同一份 ClientDiagnosticsSnapshot）。");
}


} // namespace aqua::gui
