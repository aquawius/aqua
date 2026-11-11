#include "ui_panels.h"

#include "ui_demo.h"
#include "ui_state.h"

#include <aqua/audio/audio_format.h>
#include <aqua/audio/buffer/buffer_config.h>
#include <aqua/audio/playback/audio_playback.h>
#include <aqua/net/udp/udp_config.h>

#include <imgui.h>



#include <algorithm>
#include <cfloat>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>

namespace aqua::gui {
namespace {

// 等宽字号 = UI 基准字号 × 0.875（16 → 14，与早期手工调校值一致）。
// 注意 PushFont 接收的是"未缩放"基准值：style.FontScaleDpi 会统一再乘，
// 所以这里直接用 UiState.font_size 推导，不掺 DPI。

// 全部指标的单一口径表：按 MetricId 的顺序排列（缓冲组 6 + 链路组 6）。
// 面板卡片、设置→统计的详表、tooltip 都从这里取，改口径只改这一处。
struct MetricSpec {
    const char* label;
    const char* desc;
};

constexpr MetricSpec kMetricSpecs[kMetricIdCount] = {
    { "缓冲水位", "JitterBuffer 当前占用槽位比例（其下方「占用」的百分比形式）" },
    { "占用", "已占用槽位 / 容量（槽）。水位百分比 = 它除以容量。" },
    { "领先", "缓冲领先播放的时间量（lead_slots 换算，与「目标」同口径）" },
    { "目标", "自适应目标（随网络抖动 / 到达峰值调整；固定模式下是钉住值）" },
    { "欠载", "播放头拿不到真实音频的比例：JB 按帧算，store 按槽算（缺槽 ÷ 已播槽）" },
    { "重锚/掩盖", "重锚次数 / 被掩盖的槽数（Opus PLC 或 PCM 重复末帧；非零 = 能听见的中断）" },
    { "网络抖动", "到达抖动的平滑估计（RFC 3550 interarrival，只观测不驱动水位）" },
    { "缺口率", "接收序列缺口率（乱序与丢包都计入）" },
    { "到达速率", "UDP 音频包到达速率（两次快照的收包差值 / 实际间隔，平滑后）" },
    { "接收量", "本次会话累计收到的字节数（音频 + 心跳）" },
    { "发送量", "本次会话累计发出的字节数（心跳 + 回执）" },
    { "乱序/迟到", "乱序到达的包 / 到达太晚已被跳过的包（迟到会直接造成掩盖）" },
    { "心跳", "链路存活：心跳 ACK 正常 / 连续未回应的次数。**不显示「距上次 ACK」**——那是"
              "相位量，跟 1 s 的心跳周期比着锯齿跳，放主页只会误导；原始毫秒数在设置→统计" },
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
    return mono_size_for(s.font_size);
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
    const auto& jb = d.jitter_buffer;
    char buf[64];
    switch (id) {
    case MetricId::WaterPct:
        std::snprintf(buf, sizeof(buf), "%.1f %%", s.session.water_level * 100.0);
        break;
    case MetricId::Slots:
        // store 模式：JB 空转，used/capacity 恒 0/30。换成"lead p50 / 当前 target"，
        // 两者都除以包时长换成槽，单位仍是槽，且与上面「缓冲水位」同源。
        if (d.playout_store.enabled) {
            const double pms = s.session.packet_ms > 0.0 ? s.session.packet_ms : 1.0;
            std::snprintf(buf, sizeof(buf), "%.1f / %.1f 槽",
                d.playout_store.lead_p50_ms / pms,
                d.playout_store.target_now_ms / pms);
            break;
        }
        std::snprintf(buf, sizeof(buf), "%u / %u 槽", jb.used_slots, jb.capacity_slots);
        break;
    case MetricId::Lead:
        std::snprintf(buf, sizeof(buf), "%.1f ms", s.session.lead_ms);
        break;
    case MetricId::Target:
        std::snprintf(buf, sizeof(buf), "%.1f ms", s.session.target_ms);
        break;
    case MetricId::Underrun:
        // store 模式下 JB 不持时，underrun_* 恒 0。用"缺槽 / 已播槽"还原同一个比例：
        // play_sequence 是播放头推进到的槽序号（会话从 1 起），等价于"已播槽数"。
        if (d.playout_store.enabled) {
            const double played = static_cast<double>(d.playout_store.play_sequence);
            const double ratio = played > 0.0
                ? static_cast<double>(d.playout_store.missing_slots) / played
                : 0.0;
            std::snprintf(buf, sizeof(buf), "%.2f %%", ratio * 100.0);
        } else {
            std::snprintf(buf, sizeof(buf), "%.2f %%", s.session.underrun_ratio * 100.0);
        }
        break;
    case MetricId::Glitches:
        // 掩盖 = Opus PLC + PCM 重复末帧，两者互斥、都是 missing 的子集。
        // 不要用 missing − forward_jumps：missing 是槽数、forward_jumps 是事件次数，
        // 相减既没意义，又会把"没掩盖成、直接播了静音"的槽算成已掩盖——
        // 那正是这块磁贴要暴露的东西。另外二者没有大小关系，uint64 相减会回绕成 1.8e19。
        if (d.playout_store.enabled) {
            std::snprintf(buf, sizeof(buf), "%llu / %llu",
                static_cast<unsigned long long>(d.playout_store.reanchors),
                static_cast<unsigned long long>(d.playout_store.plc_slots
                    + d.playout_store.fill_slots));
        } else {
            std::snprintf(buf, sizeof(buf), "%llu / %llu",
                static_cast<unsigned long long>(jb.reanchor_count),
                static_cast<unsigned long long>(jb.concealed_slots));
        }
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
    switch (id) {
    case MetricId::WaterPct:
        return water_color(s.session.water_level);
    case MetricId::Slots:
        // store 模式下 JB 不持时，used_slots 恒 0 —— 直接用它会把这一格画成红色"0/30"，
        // 看起来像缓冲空着。改用 store 自己的两个数（lead/target，1.0 = 压在目标上）。
        if (d.playout_store.enabled) {
            const double pms = s.session.packet_ms > 0.0 ? s.session.packet_ms : 1.0;
            return water_color(d.playout_store.target_now_ms > 0.0
                    ? d.playout_store.lead_p50_ms / d.playout_store.target_now_ms
                    : 0.0);
        }
        return water_color(d.jitter_buffer.capacity_slots > 0
                ? static_cast<double>(d.jitter_buffer.used_slots)
                    / static_cast<double>(d.jitter_buffer.capacity_slots)
                : 0.0);
    case MetricId::Underrun: {
        // 与 metric_text 同口径：store 下用 missing / play_sequence，否则颜色永远绿。
        if (!d.playout_store.enabled) {
            return underrun_color(s.session.underrun_ratio);
        }
        const double played = static_cast<double>(d.playout_store.play_sequence);
        return underrun_color(played > 0.0
                ? static_cast<double>(d.playout_store.missing_slots) / played
                : 0.0);
    }
    case MetricId::Glitches: {
        if (!d.playout_store.enabled) {
            return (d.jitter_buffer.reanchor_count > 0 || d.jitter_buffer.concealed_slots > 0)
                ? red : normal;
        }
        // 掩盖本身会伤人耳（PLC 上限 50 ms、重复末帧会嗡），所以非零即红；
        // 掩盖失败（plc_fail / decode_fail）是直接静音，更要红。
        const std::uint64_t concealed = d.playout_store.plc_slots + d.playout_store.fill_slots;
        return (d.playout_store.reanchors > 0
                   || concealed > 0
                   || d.playout_store.plc_fail_slots > 0
                   || d.playout_store.decode_fail_slots > 0)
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
    ImGui::TableSetupColumn("key", ImGuiTableColumnFlags_WidthFixed, 148.0f);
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

// 同上，fmt 是 printf 风格。live=false 时值一律 "-"：占位而不是上一场会话的残留
// ——统计页和连接页同一套规矩（不连接时也要显示完整的分节）。
void stat_row(const UiState& s, bool live, const char* key, const char* fmt, ...)
{
    if (!live) {
        stat_row_text(s, key, "-");
        return;
    }
    char buf[64];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    stat_row_text(s, key, buf);
}

// 字符串版的 live 门控：与 stat_row(s, live, ...) 对称。断开后会话层**不清空**
// diag / diag_ex（遥测面板还要显示会话固定信息），统计页必须自己挡住残留值，
// 否则「最近错误码 / 实际对端 / 掩盖开关」等行会停在上一场会话的数字上。
void stat_row_live_text(const UiState& s, bool live, const char* key, const std::string& text)
{
    stat_row_text(s, key, live ? text : std::string("-"));
}

// 编码枚举 → 显示名（与 client_session 的 encoding_label 同口径：PCM_F32LE →
// "PCM F32LE"）。远端格式分节用。
std::string remote_encoding_name(int enc)
{
    switch (static_cast<aqua::audio::AudioEncoding>(enc)) {
    case aqua::audio::AudioEncoding::PCM_S16LE: return "PCM S16LE";
    case aqua::audio::AudioEncoding::PCM_S32LE: return "PCM S32LE";
    case aqua::audio::AudioEncoding::PCM_F32LE: return "PCM F32LE";
    case aqua::audio::AudioEncoding::PCM_S24LE: return "PCM S24LE";
    case aqua::audio::AudioEncoding::PCM_U8:    return "PCM U8";
    default:                                    return "-";
    }
}

// printf → std::string：统计行里"先判断再格式化"的值（窗口未满 / 固定模式…）
// 没法走 va 版 stat_row，统一走这里。
std::string text_of(const char* fmt, ...)
{
    char buf[96];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    return buf;
}

// TargetController 的本拍收敛路径（jitter_control.path；4 = deadband 已废弃，
// ADR-4：死区恒 0、永不可达，这里不再列它）。
const char* target_path_label(int path)
{
    switch (path) {
    case 1:  return "上升";
    case 2:  return "回落";
    case 3:  return "涨后锁跌";
    case 4:  return "死区（不可达）";
    case 5:  return "无时间基准";
    case 6:  return "风暴冻结";
    default: return "稳态";
    }
}

// 播放流后端（stream.backend = None 表示播放流没起来，后面几行都是占位）。
const char* stream_backend_label(aqua::audio::AudioStreamInfo::Backend backend)
{
    using aqua::audio::AudioStreamInfo;
    switch (backend) {
    case AudioStreamInfo::Backend::AAudio: return "AAudio";
    case AudioStreamInfo::Backend::Wasapi: return "WASAPI";
    case AudioStreamInfo::Backend::None:
    default:                               return "-";
    }
}

// 性能模式（与 AAUDIO_PERFORMANCE_MODE_* 同一取值空间，WASAPI 复用）。
const char* performance_mode_label(std::int32_t mode)
{
    using aqua::audio::AudioStreamInfo;
    switch (mode) {
    case AudioStreamInfo::kPerformanceLowLatency:  return "低延迟";
    case AudioStreamInfo::kPerformancePowerSaving: return "省电";
    case AudioStreamInfo::kPerformanceNone:        return "无";
    default:                                       return "-";
    }
}

} // namespace

// ---- 设置 → 统计 ----
// 完整明细，**分节与连接状态无关**：未连接时每一行都显示 "-"（占位），连上后原地
// 填入本次会话的值；这样可以一眼看出"这一页总共有哪些量"。分节顺序 = 数据流：
//   音频格式（会话契约）→ 实时指标（面板那 14 个数字 + 口径说明）→ 会话 →
//   网络 → 传输 → 心跳 → 抖动缓冲 → 自适应缓冲（决策层）→ 播放输出（本机链路）
// 数据源是会话层整份透传的 ClientDiagnosticsSnapshot（口径见
// client_diagnostics_snapshot.h）与会话建立结果；UI 不推演、只搬运与格式化。
void draw_stats_tab(const UiState& s)
{
    const bool demo = s.demo;
    // live = 有本次会话的真实诊断快照。断开后会话层会把所有字段清空，所以
    // "有值"与 live 等价（演示模式走自己的拟真值）。
    const bool live = (s.phase == UiPhase::Connected && s.session.live);
    const bool has_fmt = demo || live;

    if (demo) {
        ImGui::TextDisabled("演示模式：音频格式与实时指标是拟真值，其余分节为占位。");
    } else if (live) {
        ImGui::TextDisabled("会话进行中：诊断快照每 500 ms 刷新一次。");
    } else {
        ImGui::TextDisabled("未连接：以下为占位（-），连上后原地填入本次会话的数据。");
    }
    ImGui::Dummy(ImVec2(0.0f, 4.0f));

    // ---- 音频格式（会话契约；与连接页第一行同源，这里逐项拆开）----
    ImGui::SeparatorText("音频格式");
    {
        const DemoFormat demo_fmt = demo_format();
        const int sr = demo ? demo_fmt.sample_rate : s.session.sample_rate;
        const int ch = demo ? demo_fmt.channels : s.session.channels;
        const int bits = demo ? demo_fmt.bits_per_sample : s.session.bits_per_sample;
        const int kbps = demo ? demo_fmt.bitrate_kbps : s.session.bitrate_kbps;
        const int frames = demo ? demo_fmt.frame_count : s.session.frame_count;
        const double packet_ms = demo ? demo_fmt.packet_ms : s.session.packet_ms;

        char bits_txt[32];
        char kbps_txt[32];
        char frames_txt[64];
        std::snprintf(bits_txt, sizeof(bits_txt), "%d bit", bits);
        std::snprintf(kbps_txt, sizeof(kbps_txt), "%d kbps", kbps);
        std::snprintf(frames_txt, sizeof(frames_txt), "%d 帧 ≈ %.1f ms", frames, packet_ms);

        if (begin_stat_table("##stats_format")) {
            stat_row_text(s, "采样率", has_fmt ? format_sample_rate(sr) : "-");
            stat_row_text(s, "声道", has_fmt ? format_channels(ch) : "-");
            stat_row_text(s, "编码", has_fmt ? (demo ? std::string(demo_fmt.encoding) : s.session.encoding) : "-");
            stat_row_text(s, "位深", (has_fmt && bits > 0) ? std::string(bits_txt) : "-");
            stat_row_text(s, "码率", (has_fmt && kbps > 0) ? std::string(kbps_txt) : "-");
            stat_row_text(s, "帧长", (has_fmt && frames > 0) ? std::string(frames_txt) : "-");
            ImGui::EndTable();
        }
    }

    // 一句话说明放表格下方（不是每行都有）：解释"这一节是什么口径"，比逐行
    // 复述字段名有用，也不占右侧说明列的位置。
    ImGui::TextDisabled("由服务端在握手时下发，整场不变；改服务器配置后需重新连接。");

    // ---- 输出流：引擎周期与格式协商（core 2026-10-19 第二轮诊断）----
    // 回答"这一拍回调到底多大、谁在重采样"：frames_per_burst 历史上报的是引擎
    // fundamental 而不是选定周期（几何地板因此算错），现在两者都在这里。
    ImGui::SeparatorText("输出流");
    if (live && s.session.diag.stream.backend != audio::AudioStreamInfo::Backend::None) {
        const auto& ex = s.session.diag_ex;
        const auto& info = s.session.diag.stream;
        if (begin_stat_table("##stats_stream_ex")) {
            // 引擎周期：**一个数字一个家**。WASAPI = 引擎协商出的选定周期
            // （engine_period_frames）；AAudio 不报这个字段，用原生 burst 兜底。
            // 低于 0.5 ms 的上报值按"驱动未上报可信值"处理，原值放 tooltip——
            // 界面上不该出现一个物理上不可能的 "1 帧"。
            const auto period_frames = (ex.engine_period_frames != 0)
                ? ex.engine_period_frames : info.frames_per_burst;
            const bool period_sane = period_frames > 0
                && (info.sample_rate == 0
                    || static_cast<std::uint64_t>(period_frames) * 2000u >= info.sample_rate);
            stat_row_text(s, "引擎周期",
                period_sane
                    ? text_of("%u 帧（默认 %u）", period_frames, ex.engine_period_default_frames)
                    : std::string("-"));
            if (!period_sane && period_frames > 0 && ImGui::IsItemHovered()) {
                ImGui::SetTooltip("驱动上报的周期 = %u 帧（< 0.5 ms），视作未上报可信值。",
                    period_frames);
            }
            if (ex.engine_period_fundamental_frames > 0) {
                // 基本周期 = 选定周期的"粒度单位"（选定周期必是它的整数倍）。
                // 两个都报才解释得了"周期为什么是 336 而最小是 48"。
                stat_row_text(s, "引擎基本周期",
                    text_of("%u 帧（周期是它的整数倍）", ex.engine_period_fundamental_frames));
            }
            if (ex.engine_period_min_frames > 0 || ex.engine_period_max_frames > 0) {
                stat_row_text(s, "周期范围",
                    text_of("%u – %u 帧", ex.engine_period_min_frames, ex.engine_period_max_frames));
            }
            stat_row_text(s, "回调帧数", text_of("%u 帧", ex.callback_frames));
            stat_row_text(s, "引擎重采样", ex.engine_resampling ? "是（OS SRC 在线路里）" : std::string("否"));
            if (ex.mix_sample_rate > 0) {
                stat_row_text(s, "端点混音格式", text_of("%u Hz / %u ch", ex.mix_sample_rate, ex.mix_channels));
            }
            stat_row_text(s, "采样率被调整", ex.sample_rate_adjusted ? "是（系统 SRC）" : std::string("否"));
            ImGui::EndTable();
        }
        ImGui::TextDisabled("引擎周期 = 实际传给引擎的每拍帧数；「回调帧数」是几何地板（最低延迟）的输入。");

        // ---- 输出缓冲与时钟（同一件事的两种证据 + 回调开销）----
        ImGui::SeparatorText("输出缓冲与时钟");
        if (begin_stat_table("##stats_outbuf")) {
            // 输出侧延迟：buffer_size 是后端实际缓冲（AAudio = 决定输出延迟的那个
            // size，不是 capacity）；output_buffering 是**此刻**压了多少帧。
            if (ex.buffer_size_frames > 0) {
                stat_row_text(s, "端点缓冲", text_of("%u 帧", ex.buffer_size_frames));
            }
            if (ex.output_buffering_frames > 0) {
                stat_row_text(s, "输出已压", text_of("%u 帧", ex.output_buffering_frames));
            }
            // ---- 回调开销（2026-10-20）：cost 与"这一拍有多少预算"的比值才是判据
            // （core 内部存 ns；ms 只在显示层换算）。----
            if (ex.callback_cost_ns > 0) {
                // 预算分母用**本机播放流**的采样率（不是远端格式）：回调周期由
                // 设备时钟决定。
                const int out_rate = s.session.diag.stream.sample_rate;
                const double budget_ns = (ex.engine_period_frames > 0 && out_rate > 0)
                    ? static_cast<double>(ex.engine_period_frames) * 1e9
                        / static_cast<double>(out_rate)
                    : 0.0;
                if (budget_ns > 0.0) {
                    stat_row_text(s, "回调耗时（不含引擎）",
                        text_of("%.2f ms = %.0f %% 预算（峰值 %.2f ms）",
                            static_cast<double>(ex.callback_cost_ns) / 1e6,
                            static_cast<double>(ex.callback_cost_ns) / budget_ns * 100.0,
                            static_cast<double>(ex.callback_cost_max_ns) / 1e6));
                } else {
                    stat_row_text(s, "回调耗时（不含引擎）",
                        text_of("%.2f ms", static_cast<double>(ex.callback_cost_ns) / 1e6));
                }
                stat_row_text(s, "回调超周期次数", text_of("%llu",
                    static_cast<unsigned long long>(ex.callback_overruns)));
            }
            // ---- IAudioClock（WASAPI）：端点自己报的延迟，独立于我们的记账 ----
            // 位置是**设备时钟单位**（不是采样帧）：频率通常是采样率，但也可能是
            // 10 MHz 之类的硬件计数，除以频率才是秒。所以两个原样显示 + 换算秒，
            // 不假设单位。
            stat_row_text(s, "端点自报延迟",
                ex.endpoint_latency_ns > 0
                    ? text_of("%.2f ms", static_cast<double>(ex.endpoint_latency_ns) / 1e6)
                    : std::string("—（该后端/端点未上报）"));
            if (ex.clock_frequency_hz > 0) {
                // 位置是**设备时钟计数**（不是采样帧）——标签必须写清楚，否则读者
                // 会拿它和流的 48 kHz 比，算出"384 秒音频"（实际 ≈48 秒）。
                stat_row_text(s, "设备时钟",
                    text_of("%llu Hz · 位置 %llu tick（%.1f s）",
                        static_cast<unsigned long long>(ex.clock_frequency_hz),
                        static_cast<unsigned long long>(ex.clock_position_ticks),
                        static_cast<double>(ex.clock_position_ticks)
                            / static_cast<double>(ex.clock_frequency_hz)));
            }
            ImGui::EndTable();
        }
        ImGui::TextDisabled("「输出已压」是我们的记账差，「端点自报延迟」是端点自己说的——两者不一致说明"
                            "其中一方在骗人。「回调耗时」**只含我们自己的回调**，不含引擎的"
                            "GetBuffer/ReleaseBuffer —— 所以 100 % 意味着光回调就吃掉了整拍，"
                            "真实的一拍还要加上那两次 COM 调用。");
    }

    // ---- 实时指标（与连接页同源，多一列口径说明）----
    ImGui::SeparatorText("实时指标");
    const float dy = mono_baseline_dy(s);
    if (ImGui::BeginTable("##stats", 3,
            ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg
                | ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("指标", ImGuiTableColumnFlags_WidthFixed, 92.0f);
        ImGui::TableSetupColumn("当前值", ImGuiTableColumnFlags_WidthFixed, 108.0f);
        ImGui::TableSetupColumn("说明", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableHeadersRow();
        for (int i = 0; i < kMetricIdCount; ++i) {
            const MetricId id = static_cast<MetricId>(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(metric_label(id));
            ImGui::TableNextColumn();
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + dy);
            ImGui::PushFont(s.font_mono, mono_size(s));
            ImGui::TextColored(metric_color(s, id), "%s", metric_text(s, id).c_str());
            ImGui::PopFont();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", metric_desc(id));
        }
        ImGui::EndTable();
    }

    const aqua::diagnostics::ClientDiagnosticsSnapshot& d = s.session.diag;
    const aqua::gui::SessionData::DiagEx& ex = s.session.diag_ex;

    // ---- 会话（本次会话的上下文；明细层面的完整版，状态栏只放一句话）----
    ImGui::SeparatorText("会话");
    if (begin_stat_table("##stats_session")) {
        char hex[24];
        if (live) {
            std::snprintf(hex, sizeof(hex), "0x%08llX",
                static_cast<unsigned long long>(s.session.session_id));
        } else {
            std::snprintf(hex, sizeof(hex), "-");
        }
        stat_row_text(s, "会话号", hex);
        stat_row_text(s, "数据面", live ? s.session.data_plane : std::string("-"));
        stat_row_text(s, "运行时长",
            live ? format_duration(ImGui::GetTime() - s.connected_at) : std::string("-"));
        // 播放状态不在这里重复：它是实时指标表里的「播放」一项。
        ImGui::EndTable();
    }

    ImGui::TextDisabled("会话号与运行日志里每行的 session=0x… 对应，便于两边对照排障。");

    // ---- 远端协商格式（core 2026-10-19）：与"本机播放流"对照着看 ----
    // 回答"服务端给的格式和我实际播的为什么不一样"：本机播放流的采样率可能被
    // 系统 SRC 改过（见上面的「采样率被调整」），远端格式才是服务端的原样。
    ImGui::SeparatorText("远端格式");
    if (live) {
        if (ex.remote_sample_rate > 0 && begin_stat_table("##stats_remote")) {
            stat_row_text(s, "采样率", format_sample_rate(ex.remote_sample_rate));
            stat_row_text(s, "声道", format_channels(ex.remote_channels));
            stat_row_text(s, "编码", remote_encoding_name(ex.remote_encoding));
            if (ex.remote_bitrate_kbps > 0) {
                stat_row_text(s, "码率", text_of("%u kbps", ex.remote_bitrate_kbps));
            }
            stat_row_text(s, "每包帧数", text_of("%u 帧", ex.remote_frame_count));
            ImGui::EndTable();
        }
        ImGui::TextDisabled("服务端编码后的原始格式；上面「音频格式」是本机播放流的实际参数。");
    }

    // ---- 网络观测（JitterEstimator：只观测、不驱动水位）----
    ImGui::SeparatorText("网络");
    if (begin_stat_table("##stats_net")) {
        stat_row(s, live, "到达抖动", "%.2f ms", d.net.estimator_jitter_ms);
        stat_row(s, live, "路径底噪", "%.2f ms", d.net.estimator_base_delay_ms);
        stat_row(s, live, "当前 transit", "%.2f ms", d.net.estimator_transit_ms);
        stat_row(s, live, "transit 电平", "%.2f ms", d.net.estimator_transit_level_ms);
        stat_row(s, live, "乱序包", "%llu",
            static_cast<unsigned long long>(d.net.estimator_reordered_packets));
        stat_row(s, live, "迟到包", "%llu",
            static_cast<unsigned long long>(d.net.estimator_late_packets));
        stat_row(s, live, "重复包", "%llu",
            static_cast<unsigned long long>(d.net.estimator_duplicate_packets));
        stat_row(s, live, "序列缺口事件", "%llu",
            static_cast<unsigned long long>(d.net.rx_audio_sequence_gap_events));
        stat_row(s, live, "缺失帧", "%llu",
            static_cast<unsigned long long>(d.net.rx_audio_sequence_missing_frames));
        stat_row(s, live, "已收音频帧", "%llu",
            static_cast<unsigned long long>(d.net.audio_frames_accepted));
        stat_row(s, live, "畸形包", "%llu",
            static_cast<unsigned long long>(d.net.malformed_datagrams));
        // ---- 第二轮诊断扩充（core 2026-10-19）----
        stat_row(s, live, "连续收包错误", "%u", ex.rx_consecutive_errors);
        stat_row_live_text(s, live, "最近错误码",
            ex.rx_last_error_code != 0 ? text_of("%d", ex.rx_last_error_code) : std::string("-"));
        stat_row(s, live, "观测包总数", "%llu",
            static_cast<unsigned long long>(ex.estimator_packets));
        stat_row(s, live, "观测缺口事件", "%llu",
            static_cast<unsigned long long>(ex.estimator_gap_events));
        stat_row(s, live, "观测缺失包", "%llu",
            static_cast<unsigned long long>(ex.estimator_missing_packets));
        stat_row_live_text(s, live, "底噪已确立",
            ex.estimator_base_set ? std::string("是") : std::string("否（base_delay=0 是未建立）"));
        stat_row_live_text(s, live, "数据面族",
            ex.udp_family == 4 ? std::string("IPv4")
            : (ex.udp_family == 6 ? std::string("IPv6") : std::string("-")));
        stat_row_live_text(s, live, "数据面地址来源",
            ex.udp_address_from_sentinel ? std::string("服务端通告通配，复用控制面地址")
                                         : std::string("服务端通告的具体地址"));
        // 实际对端（观测值）：与上面"通告的地址"可能不同（NAT / 多网卡 / 通配地址）。
        // 空 = 还没学到（还没收到过对端回包）。
        stat_row_live_text(s, live, "实际对端",
            ex.learned_peer_endpoint.empty() ? std::string("-（尚未学到）")
                                             : ex.learned_peer_endpoint);
        ImGui::EndTable();
    }

    ImGui::TextDisabled("JitterEstimator 只观测不干预：这些值用于诊断与 target 参考，不直接改水位。");

    // ---- UDP 传输 ----
    ImGui::SeparatorText("传输");
    if (begin_stat_table("##stats_transport")) {
        stat_row(s, live, "收包", "%llu",
            static_cast<unsigned long long>(d.net.transport.rx_packets));
        stat_row_text(s, "收字节", live ? format_bytes(d.net.transport.rx_bytes) : std::string("-"));
        stat_row(s, live, "收包错误", "%llu",
            static_cast<unsigned long long>(d.net.transport.rx_errors));
        stat_row(s, live, "对端不可达", "%llu",
            static_cast<unsigned long long>(d.net.transport.rx_unreachable));
        stat_row(s, live, "发包", "%llu",
            static_cast<unsigned long long>(d.net.transport.tx_packets));
        stat_row_text(s, "发字节", live ? format_bytes(d.net.transport.tx_bytes) : std::string("-"));
        stat_row(s, live, "发送丢弃", "%llu",
            static_cast<unsigned long long>(d.net.transport.tx_dropped));
        ImGui::EndTable();
    }

    ImGui::TextDisabled("UDP 数据面的累计值；「对端不可达」持续增长通常是端口或 NAT 配置问题。");

    // ---- heartbeat（建连握手 + 稳态探活）----
    ImGui::SeparatorText("心跳");
    if (begin_stat_table("##stats_hb")) {
        stat_row(s, live, "ACK 总数", "%llu",
            static_cast<unsigned long long>(d.net.heartbeat_ack_count));
        stat_row(s, live, "连续未回应", "%u", d.net.heartbeat_ack_misses);
        stat_row(s, live, "距上次 ACK", "%lld ms / %lld ms",
            static_cast<long long>(d.net.heartbeat_ack_age_ms),
            static_cast<long long>(aqua::config::HEARTBEAT_INTERVAL.count()));
        ImGui::EndTable();
    }

    ImGui::TextDisabled("服务端每秒回一次 ACK；连续未回应达到阈值即判会话中断并触发重连。");

    // ---- 抖动缓冲 ----
    ImGui::SeparatorText("抖动缓冲");
    if (begin_stat_table("##stats_jb")) {
        const auto& jb = d.jitter_buffer;
        stat_row(s, live, "水位", "%.1f %%", jb.water_level * 100.0);
        stat_row(s, live, "占用 / 容量", "%u / %u 槽", jb.used_slots, jb.capacity_slots);
        stat_row_text(s, "领先", format_depth_ms(jb.lead_ms, jb.lead_slots));
        stat_row_text(s, "目标", format_depth_ms(jb.target_ms, jb.target_slots));
        stat_row_text(s, "目标区间",
            format_depth_range_ms(static_cast<double>(d.jitter_control.min_slots) * jb.packet_ms,
                d.jitter_control.min_slots,
                static_cast<double>(d.jitter_control.max_slots) * jb.packet_ms,
                d.jitter_control.max_slots));
        stat_row(s, live, "播放序列", "%llu",
            static_cast<unsigned long long>(jb.play_sequence));
        stat_row(s, live, "最高收到序列", "%llu",
            static_cast<unsigned long long>(jb.highest_received_sequence));
        stat_row(s, live, "欠载次数", "%llu",
            static_cast<unsigned long long>(jb.underrun_events));
        stat_row(s, live, "欠载帧", "%llu",
            static_cast<unsigned long long>(jb.underrun_frames));
        stat_row(s, live, "欠载占比", "%.2f %%", jb.underrun_ratio * 100.0);
        stat_row(s, live, "掩盖 / 饱和退回", "%llu / %llu 槽",
            static_cast<unsigned long long>(jb.concealed_slots),
            static_cast<unsigned long long>(jb.concealed_saturated_slots));
        stat_row(s, live, "Fill / Drop 占比", "%.2f %% / %.2f %%",
            jb.fill_duty * 100.0, jb.drop_duty * 100.0);
        // ---- Fill / Drop / push 的**次数与槽数**（2026-10-20 补回）----
        // 上面那行是"占空比"（帧占比），这里是"发生了多少次 / 丢了多少槽"——两者
        // 回答不同的问题：占比低可能是因为链路好（分母大），次数才能看出抖动本身。
        // 这一度被当成"与抖动缓冲表重复"删掉了，但表里原本并没有它们（表里只有
        // 占比），于是这 8 个计数在 GUI 上无处可见。
        stat_row(s, live, "Fill / Drop 次数", "%llu / %llu",
            static_cast<unsigned long long>(jb.fill_episodes),
            static_cast<unsigned long long>(jb.drop_episodes));
        stat_row(s, live, "Fill / Drop 槽数", "%llu / %llu",
            static_cast<unsigned long long>(jb.fill_corrected_slots),
            static_cast<unsigned long long>(jb.drop_skipped_slots));
        stat_row(s, live, "push 接受 / 拒绝", "%llu / %llu",
            static_cast<unsigned long long>(jb.push_accepted),
            static_cast<unsigned long long>(jb.push_rejected));
        stat_row(s, live, "迟到拒收", "%llu",
            static_cast<unsigned long long>(jb.push_rejected_late));
        stat_row(s, live, "拼接次数", "%llu",
            static_cast<unsigned long long>(jb.splice_events));
        stat_row(s, live, "重锚次数", "%llu",
            static_cast<unsigned long long>(jb.reanchor_count));
        // ---- reanchor 的代价与原因（2026-10-20）----
        stat_row(s, live, "重锚丢弃", "%llu 槽（累计）",
            static_cast<unsigned long long>(ex.reanchor_dropped_slots));
        if (live && ex.reanchor_reason != 0) {
            const char* why = ex.reanchor_reason == 1   ? "缺口断裂（producer 远超前）"
                : ex.reanchor_reason == 2               ? "启动前远超前"
                : ex.reanchor_reason == 3               ? "Hold 卡死兜底"
                                                        : "未知";
            stat_row_text(s, "最近重锚",
                text_of("丢 %u 槽 · %s", ex.reanchor_dropped_last, why));
        }
        // ---- 第二轮诊断扩充（core 2026-10-19）----
        stat_row(s, live, "最旧已收序列", "%llu",
            static_cast<unsigned long long>(ex.oldest_received_sequence));
        // 区间空洞 = 真实 lead − 已占用：领先跨度里没有真实音频的槽数。
        // **不能用 highest − oldest**：oldest 是"本场见过的最旧序列"（单调跟踪，
        // ring 淘汰不回写），那个差是会话跨度，30 槽的缓冲会算出几百槽。
        //
        // 也不能直接用 jb.lead_slots：core 把它**裁剪到容量**（reanchor 待应用
        // 期间 highest 被抬高、真实 lead 会超窗），于是裁剪后的 lead 恰好在
        // "确实有洞"的时刻把洞算没了（还可能印出"领先范围内都是真音频"）。
        // 真实 lead 用序列号自己算：highest − play + 1（未锚定时退回 core 的值）。
        unsigned long long true_lead = jb.lead_slots;
        if (jb.play_sequence != 0 && jb.highest_received_sequence >= jb.play_sequence) {
            true_lead = jb.highest_received_sequence - jb.play_sequence + 1;
        }
        if (live && true_lead > jb.used_slots) {
            const auto hole_slots = static_cast<std::uint32_t>(true_lead - jb.used_slots);
            stat_row_text(s, "区间空洞",
                format_depth_ms(static_cast<double>(hole_slots) * jb.packet_ms, hole_slots)
                    + text_of("（领先 %llu − 已占用 %u）", true_lead, jb.used_slots));
        } else if (live) {
            stat_row_text(s, "区间空洞", "0.0 ms（领先范围内都是真音频）");
        }
        stat_row_live_text(s, live, "掩盖 / 拼接开关",
            text_of("%s / %s", ex.conceal_enabled ? "掩盖开" : "掩盖关",
                ex.splice_enabled ? "拼接 crossfade 开" : "拼接硬切"));
        stat_row_live_text(s, live, "拼接淡入淡出",
            ex.splice_enabled ? text_of("%u 帧", ex.splice_xfade_frames) : std::string("-"));
        stat_row_text(s, "掩盖上限",
            format_depth_ms(static_cast<double>(ex.conceal_max_slots) * jb.packet_ms,
                ex.conceal_max_slots));
        stat_row_text(s, "启动预填充",
            format_depth_ms(static_cast<double>(ex.startup_slots) * jb.packet_ms, ex.startup_slots));
        stat_row_text(s, "启动初始 target",
            format_depth_ms(static_cast<double>(ex.initial_target_slots) * jb.packet_ms,
                ex.initial_target_slots));
        ImGui::EndTable();
    }

    ImGui::TextDisabled("执行层：缓冲里存了多少音频、领先目标多久、欠载与掩盖各发生多少次。"
                        "「掩盖 / 拼接开关」解释计数为 0 是没触发还是功能没开。");

    // ---- 自适应缓冲（TargetController 决策层：为什么 target 是现在这样）----
    // 上面「抖动缓冲」讲的是执行层的**结果**，这一节讲**为什么**：期望值与实际值
    // 不等 = 被下限抬起 / 上限夹住 / 涨后锁跌 / 风暴冻结按住，具体看「限位」与
    // 「收敛路径」两行。固定模式（--jb-fixed-target）下 controller 不创建，
    // 决策层字段全 0，与 Android 的「自适应缓冲」卡同一口径。
    ImGui::SeparatorText("自适应缓冲");
    if (begin_stat_table("##stats_ctl")) {
        const auto& jc = d.jitter_control;
        stat_row_text(s, "模式", live ? (jc.adaptive ? std::string("自适应") : std::string("固定"))
                                      : std::string("-"));
        stat_row_text(s, "期望 target",
            format_depth_ms(static_cast<double>(jc.desired_slots) * d.jitter_buffer.packet_ms,
                jc.desired_slots));
        stat_row_text(s, "可用区间",
            format_depth_range_ms(static_cast<double>(jc.min_slots) * d.jitter_buffer.packet_ms,
                jc.min_slots, static_cast<double>(jc.max_slots) * d.jitter_buffer.packet_ms,
                jc.max_slots));
        std::string bound = "-";
        if (live) {
            bound = jc.floor_bound ? "下限抬起" : (jc.cap_bound ? "上限夹住" : "—");
        }
        stat_row_text(s, "限位", bound);
        stat_row_text(s, "余量来源",
            live ? (jc.margin_source == 1 ? std::string("断流峰值") : std::string("尾部分位"))
                 : std::string("-"));
        stat_row_text(s, "收敛路径", live ? std::string(target_path_label(jc.path))
                                          : std::string("-"));
        stat_row(s, live, "欠载补偿", "+%.1f 槽", jc.underrun_penalty);
        stat_row(s, live, "涨后锁跌剩余", "%.0f ms", jc.dwell_remaining_ms);
        stat_row(s, live, "跌侧限速额度", "%.1f 槽", jc.fall_room_slots);
        stat_row(s, live, "几何地板", "%u 槽", jc.geometric_floor_slots);
        // 尾部 P99 < 0 = 窗口未满（样本 < JB_TAIL_MIN_SAMPLES，直方图还没成型）。
        stat_row_text(s, "尾部 P99",
            live ? (jc.tail_p99_ms < 0.0 ? std::string("窗口未满")
                                        : text_of("%.1f ms", jc.tail_p99_ms))
                : std::string("-"));
        stat_row_text(s, "尾部样本",
            live ? text_of("%llu / %u（满窗）", static_cast<unsigned long long>(jc.tail_samples),
                       aqua::config::JB_TAIL_WINDOW_PACKETS)
                 : std::string("-"));
        stat_row(s, live, "抖动余量", "%.1f 槽", jc.tail_margin_slots);
        stat_row(s, live, "断流事件", "%llu", static_cast<unsigned long long>(jc.stall_events));
        stat_row(s, live, "断流峰值", "%.1f ms", jc.stall_peak_ms);
        stat_row(s, live, "最近断流间隔", "%.1f ms", jc.last_stall_gap_ms);
        stat_row(s, live, "包间隔", "%.2f ms", jc.arrival_interval_ms);
        stat_row(s, live, "告警带", "%u – %u 槽", jc.band_warning_low, jc.band_warning_high);
        stat_row(s, live, "正常带", "%u – %u 槽", jc.band_normal_low, jc.band_normal_high);
        stat_row(s, live, "当前掩盖", "%u 槽", jc.conceal_run_slots);
        stat_row(s, live, "当前缺帧", "%u 槽", jc.underrun_run_slots);
        // ---- 第二轮诊断扩充（core 2026-10-19）：拆解"target 为什么是这个值" ----
        stat_row(s, live, "生效下限", "%u 槽", ex.effective_min_slots);
        stat_row_live_text(s, live, "风暴保持",
            ex.in_storm ? std::string("是（目标被冻住）") : std::string("否"));
        stat_row(s, live, "峰值项给量", "%.2f 槽（上限 %.2f）",
            ex.last_stall_margin_slots, ex.stall_peak_cap_slots);
        stat_row(s, live, "跌侧限速", "%.1f 槽/秒", ex.fall_rate_slots_per_sec);
        ImGui::EndTable();
    }

    ImGui::TextDisabled("决策层：target 为什么是当前值——被下限抬起、上限夹住，还是正在锁跌。");

    // ---- 播放消费（ClientRuntime 自己的拉取统计：吐了多少帧、多少是静音）----
    // 与「抖动缓冲」的分工：那边是**缓冲里发生了什么**（欠载/掩盖/Fill/Drop/push），
    // 这里只回答"拉出去的帧里有多少是静音"。以前这一段混着 JB 的计数，
    // 同一批数字在两张表里各出现一次，读的人得自己判断哪张是权威。
    ImGui::SeparatorText("播放消费");
    if (begin_stat_table("##stats_pull")) {
        const auto& pb = d.playback;
        const auto& jb = d.jitter_buffer;
        stat_row(s, live, "拉取调用", "%llu", static_cast<unsigned long long>(pb.pull_calls));
        stat_row(s, live, "输出帧", "%llu", static_cast<unsigned long long>(pb.pull_frames));
        stat_row(s, live, "静音帧", "%llu",
            static_cast<unsigned long long>(pb.pull_silence_frames));
        stat_row_text(s, "静音占比",
            live ? text_of("%.3f %%", pb.pull_frames > 0
                       ? static_cast<double>(pb.pull_silence_frames) * 100.0
                           / static_cast<double>(pb.pull_frames)
                       : 0.0)
                 : std::string("-"));
        stat_row(s, live, "当前连续静音", "%llu 帧",
            static_cast<unsigned long long>(jb.consecutive_silence_frames));
        stat_row(s, live, "最长静音连续", "%llu 帧",
            static_cast<unsigned long long>(jb.max_silence_run_frames));
        ImGui::EndTable();
    }
    ImGui::TextDisabled("静音帧是 JB 为修正时间轴（预滚 / 低水位 Hold）主动吐的，"
                        "与「欠载」（没数据可用）不同口径；欠载 / 掩盖 / 拼接的计数在「抖动缓冲」。");

    // ---- 存储播放（--playout-store）----
    // 仅当这条路径真的在跑时出现：它描述的是"谁在持时、谁在播"，
    // 路径没启用时这一节不存在（画一排 "-" 只会让人以为它在工作）。
    if (d.playout_store.enabled) {
        const auto& ps = d.playout_store;
        ImGui::SeparatorText("存储播放");
        if (begin_stat_table("##stats_store")) {
            stat_row_text(s, "起始深度", format_ms(ps.start_lead_ms));
            stat_row_text(s, "跳过", format_ms(ps.start_skip_ms));
            stat_row_text(s, "lead p50 / p99",
                text_of("%.1f / %.1f ms", ps.lead_p50_ms, ps.lead_p99_ms));
            stat_row_text(s, "当前 target", format_ms(ps.target_now_ms));
            stat_row_text(s, "影子 target（空转 JB 的估计）", format_ms(ps.init_target_ms));
            stat_row(s, live, "目标变更 / epoch", "%llu / %llu",
                static_cast<unsigned long long>(ps.target_changes),
                static_cast<unsigned long long>(ps.epoch));
            stat_row(s, live, "重锚 / 前跳", "%llu / %llu",
                static_cast<unsigned long long>(ps.reanchors),
                static_cast<unsigned long long>(ps.forward_jumps));
            stat_row(s, live, "late / 越窗", "%llu / %llu",
                static_cast<unsigned long long>(ps.late),
                static_cast<unsigned long long>(ps.out_of_window));
            stat_row(s, live, "missing · plc · fail", "%llu · %llu · %llu",
                static_cast<unsigned long long>(ps.missing_slots),
                static_cast<unsigned long long>(ps.plc_slots),
                static_cast<unsigned long long>(ps.plc_fail_slots));
            stat_row_text(s, "decode p99", text_of("%.1f µs", ps.decode_p99_us));
            stat_row(s, live, "超过 2× target", "%llu",
                static_cast<unsigned long long>(ps.lead_over_double));
            // 少了这一行，BeginTable 就不会被收掉：ImGui 在下一帧断言
            // "Missing EndTable()"，Debug 版直接弹终止/重试/忽略。
            // 这一节只在 store 生效时出现，所以默认路径切过去之前它从未渲染过——
            // 缺的那一行也就一直没被触发。
            ImGui::EndTable();
        }
        ImGui::TextDisabled("默认路径（PacketStore 持时 + 播放）；JB 只是空转的影子，不持时也不播放。");
        ImGui::TextDisabled("回退旧路径需命令行：--legacy-jitter-buffer");
    }

    // ---- 输出设备（后端能力 + 输出侧延迟 + 事件卫生）----
    ImGui::SeparatorText("输出设备");
    if (begin_stat_table("##stats_outdev")) {
        const auto& info = d.stream;
        const bool has_stream = live
            && info.backend != aqua::audio::AudioStreamInfo::Backend::None;
        stat_row_text(s, "流后端", has_stream ? std::string(stream_backend_label(info.backend))
                                              : std::string("-"));
        stat_row_text(s, "流采样率 / 声道",
            has_stream ? text_of("%u Hz / %u", info.sample_rate, info.channels)
                       : std::string("-"));
        stat_row_text(s, "性能模式",
            has_stream ? std::string(performance_mode_label(info.performance_mode))
                       : std::string("-"));
        // 引擎周期已在上面的「输出流」一节里给了一个家（WASAPI = 选定周期，
        // AAudio = 原生 burst）——这里不再重复印同一个数。
        stat_row_text(s, "设备缓冲容量",
            (has_stream && info.buffer_capacity_frames > 0)
                ? text_of("%u 帧", info.buffer_capacity_frames) : std::string("-"));
        stat_row(s, live, "后端回调", "%llu", static_cast<unsigned long long>(info.callback_count));
        stat_row(s, live, "端点填充", "%u 帧", info.current_padding_frames);
        // 本机延迟合计 = 抖动缓冲里积压的音频（lead）+ 设备端点里排队的（padding）。
        // 这是"本机能听到的最短延迟"的可测部分：不含网络单程与 DAC 自身缓冲，
        // 所以叫"本机延迟"而不是"端到端"（那需要包内时间戳 + 时钟同步）。
        if (live && info.sample_rate > 0) {
            const double padding_ms = static_cast<double>(info.current_padding_frames) * 1000.0
                / static_cast<double>(info.sample_rate);
            // store 生效时 jb.lead_ms 是空转 JB 的影子值，不是实际播放深度。
            const bool store_active = d.playout_store.enabled;
            const double buffer_ms = store_active ? d.playout_store.lead_p50_ms
                                                  : d.jitter_buffer.lead_ms;
            stat_row_text(s, store_active ? "本机延迟（合计，含 store 缓冲 p50）"
                                          : "本机延迟（合计，含 JB 缓冲）",
                text_of("%.1f ms = 缓冲 %.1f + 设备 %.1f", buffer_ms + padding_ms, buffer_ms,
                    padding_ms));
        } else {
            stat_row_text(s, "本机延迟（合计）", "-");
        }
        stat_row(s, live, "设备 XRun", "%llu", static_cast<unsigned long long>(info.xrun_count));
        stat_row(s, live, "缓冲满跳过", "%llu",
            static_cast<unsigned long long>(ex.empty_event_skips));
        // 「可写帧数」= 这次事件时端点空出了多少帧。**远大于一拍 = 设备一次抽走
        // 多截 = 输出侧欠载**（对照上一行的「缓冲满跳过」：那是跑在设备前面）。
        stat_row(s, live, "可写帧数", "%u 帧", ex.catchup_frames);
        stat_row(s, live, "可写帧数峰值", "%u 帧", ex.catchup_frames_max);
        stat_row(s, live, "过期事件丢弃", "%llu",
            static_cast<unsigned long long>(ex.stale_events_dropped));
        ImGui::EndTable();
    }
    ImGui::TextDisabled("本机播放链路；「本机延迟」= 缓冲领先 + 设备排队，不含网络单程。");
    // 这两行的方向最容易读反（曾经把"缓冲满"当成欠载）：明确写出来。
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("「缓冲满跳过」：事件来时缓冲仍满（跑在设备前面，不是欠载）；"
                       "「可写帧数」远大于一拍才是输出侧欠载。");
    ImGui::PopStyleColor();

    // ---- 路由与切换（请求 vs 实际；运行期切设备后能看出落在哪）----
    ImGui::SeparatorText("路由与切换");
    if (begin_stat_table("##stats_route")) {
        stat_row_text(s, "路由模式",
            live ? std::string(aqua::audio::route_intent_owner_label(d.route_mode))
                 : std::string("-"));
        stat_row_text(s, "请求设备",
            live ? (d.requested_device_id.empty() ? std::string("跟随系统")
                                                  : std::string(d.requested_device_id.value()))
                 : std::string("-"));
        stat_row_text(s, "实际输出设备",
            (live && !d.stream.device_id.empty())
                ? std::string(d.stream.device_id.value()) : std::string("-"));
        // 值列装不下 WASAPI 的长 endpoint id（会被裁掉一截）：悬停看全文。
        if (live && !d.stream.device_id.empty() && ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", d.stream.device_id.value().c_str());
        }
        stat_row(s, live, "切换序号", "%u", d.switch_seq);
        stat_row_text(s, "最近切换",
            live ? (d.switch_result.outcome == aqua::audio::SwitchOutcome::None
                       ? std::string("尚无")
                       : text_of("%s（%u ms）",
                           aqua::audio::switch_outcome_name(d.switch_result.outcome),
                           d.switch_result.duration_ms))
                 : std::string("-"));
        ImGui::EndTable();
    }
    ImGui::TextDisabled("「请求」是下拉框选的，「实际」是 core 决策后落到的设备；"
                        "降级 / 兜底 / 自动跟随时两者不同（详见运行日志）。");

    ImGui::Dummy(ImVec2(0.0f, 4.0f));
    ImGui::TextDisabled("字段口径与 CLI / Android 的诊断一致（同一份 ClientDiagnosticsSnapshot）。");


}

} // namespace aqua::gui
